/* columns.c: columns of values, their list in a file, and conditions on them (columns.h). */
#define _POSIX_C_SOURCE 200809L /* strnlen */
#include "columns.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpt2.h"
#include "sys.h"
#include "ztable.h"

#define LOWEST (-(INT64_C(1) << 62)) /* of what a column can begin with: no sum of 64 bits can go wrong */

static void store_le(unsigned char *p, uint64_t v, unsigned bytes)
{
    for (unsigned i = 0u; i < bytes; i++)
        p[i] = (unsigned char)(v >> 8u * i);
}

static uint64_t load_le(const unsigned char *p, unsigned bytes)
{
    uint64_t v = 0u;
    for (unsigned i = bytes; i-- > 0u;)
        v = v << 8 | p[i];
    return v;
}

static int say(char *why, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    (void)vsnprintf(why, size, format, args);
    va_end(args);
    return -1;
}

static uint32_t bits_of(uint32_t v)
{
    uint32_t bits = 0u;
    for (; v != 0u; v >>= 1)
        bits++;
    return bits;
}

void columns_free(struct columns *cs)
{
    for (uint32_t i = 0u; i < cs->n; i++)
        free(cs->c[i].name_at);
    free(cs->bytes);
    memset(cs, 0, sizeof *cs);
}

uint32_t columns_lay_out(struct columns *cs)
{
    uint32_t bits = 0u;
    for (uint32_t i = cs->n; i-- > 0u;) {
        cs->c[i].bits = bits_of(cs->c[i].most);
        cs->c[i].shift = bits;
        bits += cs->c[i].bits;
    }
    return bits;
}

/* Every table of points has columns with these names already. */
#define TAKEN "lon lat time time_utc x y row geometry"

static int name_ok(const char *s, size_t n)
{
    char word[COLUMN_NAME + 3u] = " ";
    if (n == 0u || n > COLUMN_NAME || s[0] < 'a' || s[0] > 'z')
        return 0;
    for (size_t i = 0u; i < n; i++) {
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_'))
            return 0;
        word[i + 1u] = s[i];
    }
    word[n + 1u] = ' ';
    return strstr(" " TAKEN " ", word) == NULL;
}

/* ---- Numbers */

int decimal_units(const char *s, size_t n, uint32_t decimals, int64_t *out)
{
    const char *p = s, *const end = s + n;
    const int minus = p < end && *p == '-';
    p += p < end && (*p == '-' || *p == '+');
    const char *const from = p;
    long whole = 0, digits = 0, exponent = 0;
    for (; p < end && *p >= '0' && *p <= '9'; p++)
        whole++;
    digits = whole;
    if (p < end && *p == '.') {
        for (p++; p < end && *p >= '0' && *p <= '9'; p++)
            digits++;
    }
    const char *const to = p;
    if (digits == 0)
        return -1;
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        const int down = p < end && *p == '-';
        p += p < end && (*p == '-' || *p == '+');
        if (p == end)
            return -1;
        for (; p < end && *p >= '0' && *p <= '9'; p++)
            exponent = exponent < 1000000 ? exponent * 10 + (*p - '0') : exponent;
        exponent = down ? -exponent : exponent;
    }
    if (p != end)
        return -1;

    long left = whole + exponent + (long)decimals; /* so many digits are whole units */
    uint64_t v = 0u;
    int cut = 0;
    for (p = from; p < to || (left > 0 && v != 0u); p++) {
        if (p < to && *p == '.')
            continue;
        const unsigned digit = p < to ? (unsigned)(*p - '0') : 0u;
        if (left > 0) {
            if (v > (UINT64_C(1) << 62) / 10u || (v = v * 10u + digit) >> 62 != 0u)
                return -2;
        } else if (left == 0) {
            cut = digit > 5u ? 3 : digit == 5u ? 2 : digit != 0u;
        } else {
            cut |= digit != 0u;
        }
        left--;
    }
    *out = minus ? -(int64_t)v : (int64_t)v;
    return cut;
}

uint32_t column_from_text(const struct column *c, const char *s, size_t n, enum column_fit *how)
{
    int64_t units = 0;
    if (n == 0u) {
        *how = COLUMN_NONE;
        return 0u;
    }
    const int cut = decimal_units(s, n, c->decimals, &units);
    if (cut == -1) {
        *how = COLUMN_UNREADABLE;
        return 0u;
    }
    if (cut >= 2) /* half a unit goes away from zero */
        units += s[0] == '-' ? -1 : 1;
    if (cut < 0 || (uint64_t)units - (uint64_t)c->lowest >= c->most) { /* (below the lowest: a huge number) */
        *how = COLUMN_OUTSIDE;
        return 0u;
    }
    *how = cut == 0 ? COLUMN_EXACT : COLUMN_ROUNDED;
    return (uint32_t)((uint64_t)units - (uint64_t)c->lowest) + 1u;
}

uint32_t column_from_double(const struct column *c, double x, enum column_fit *how)
{
    double ten = 1.0;
    for (uint32_t i = 0u; i < c->decimals; i++)
        ten *= 10.0;
    /* Half a unit goes away from zero. 1.005 has no double, and the nearest one lies below it; but as it is that of 1.005, it goes the way of 1.005. */
    const double all = fabs(x), whole = floor(all * ten), units = copysign(all >= (whole + 0.5) / ten ? whole + 1.0 : whole, x);
    if (isnan(x) || (c->category && x == 0.0)) {
        *how = COLUMN_NONE;
        return 0u;
    }
    if (isinf(x) || (c->category && (units != x || x < 1.0 || x > c->most))) {
        *how = COLUMN_UNREADABLE;
        return 0u;
    }
    if (units < (double)c->lowest || units > (double)(c->lowest + (int64_t)(c->most - 1u))) {
        *how = COLUMN_OUTSIDE;
        return 0u;
    }
    *how = units / ten == x ? COLUMN_EXACT : COLUMN_ROUNDED; /* the double nearest to the decimal */
    return (uint32_t)((int64_t)units - c->lowest) + 1u;
}

static size_t put_decimal(uint64_t whole, uint32_t decimals, int minus, char *out)
{
    char back[DECIMAL_TEXT];
    size_t n = 0u, size = 0u;
    do {
        back[n++] = (char)('0' + whole % 10u);
        whole /= 10u;
        if (n == decimals)
            back[n++] = '.';
    } while (whole != 0u || n < decimals + (decimals != 0u) + 1u);
    if (minus)
        back[n++] = '-';
    while (n > 0u)
        out[size++] = back[--n];
    out[size] = '\0';
    return size;
}

size_t decimal_text(int64_t units, uint32_t decimals, char out[DECIMAL_TEXT])
{
    return put_decimal(units < 0 ? -(uint64_t)units : (uint64_t)units, decimals, units < 0, out);
}

size_t average_text(int64_t units, uint64_t n, uint32_t decimals, char out[AVERAGE_TEXT])
{
    const uint64_t all = units < 0 ? -(uint64_t)units : (uint64_t)units;
    uint64_t whole = all / n, rest = all % n; /* at most 2^40 points or so: ten times `rest` fits */
    uint32_t more = 0u;
    for (int i = 0; i < 6; i++) {
        rest *= 10u;
        more = more * 10u + (uint32_t)(rest / n);
        rest %= n;
    }
    if (rest >= n - rest && ++more == 1000000u) {
        more = 0u;
        whole++;
    }
    size_t size = put_decimal(whole, decimals, units < 0 && (whole != 0u || more != 0u), out);
    if (decimals == 0u)
        out[size++] = '.';
    for (uint32_t ten = 100000u; ten != 0u; ten /= 10u)
        out[size++] = (char)('0' + more / ten % 10u);
    out[size] = '\0';
    return size;
}

/* ---- Options of import */

/* A whole number up to `most`. */
static int small_number(const char *s, size_t n, uint32_t most, uint32_t *out)
{
    uint32_t v = 0u;
    if (n == 0u || n > 9u)
        return -1;
    for (size_t i = 0u; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    *out = v;
    return v <= most ? 0 : -1;
}

/* LOW..HIGH, exactly in the column's units. */
static int read_range(struct column *c, const char *s, size_t n)
{
    int64_t low = 0, high = 0;
    for (size_t i = 0u; i + 1u < n; i++) {
        if (s[i] != '.' || s[i + 1u] != '.')
            continue;
        if (s[i + 2u] == '.' /* 0...5; (there is always a byte behind) */ || decimal_units(s, i, c->decimals, &low) != 0 ||
            decimal_units(s + i + 2u, n - i - 2u, c->decimals, &high) != 0 || (uint64_t)high - (uint64_t)low >= UINT32_MAX) /* (also if LOW is above HIGH) */
            return -1;
        c->lowest = low;
        c->most = (uint32_t)((uint64_t)high - (uint64_t)low) + 1u;
        return 0;
    }
    return -1;
}

int column_read_option(struct columns *cs, int category, const char *text, const char **source, size_t *source_size, char *why, size_t why_size)
{
    const char *const equal = strchr(text, '=');
    if (cs->n == COLUMNS_MOST)
        return say(why, why_size, "want at most %u columns of values", COLUMNS_MOST);
    if (equal == NULL || !name_ok(text, (size_t)(equal - text)))
        return say(why, why_size, "want NAME=COLUMN, and a NAME of 1 to %u of a-z 0-9 _ that begins with a letter and is none of " TAKEN, COLUMN_NAME);
    struct column c = {.category = category, .lowest = category ? 1 : -INT64_C(2147483647), .most = category ? COLUMN_NAMES_USUAL : UINT32_MAX};
    memcpy(c.name, text, (size_t)(equal - text));
    for (uint32_t i = 0u; i < cs->n; i++) {
        if (strcmp(cs->c[i].name, c.name) == 0)
            return say(why, why_size, "there is a column with this name already");
    }
    const char *const from = equal + 1, *const colon = strchr(from, ':');
    *source = from;
    *source_size = colon != NULL ? (size_t)(colon - from) : strlen(from);
    if (*source_size == 0u)
        return say(why, why_size, "want NAME=COLUMN: which column of the input?");
    if (colon != NULL && category) {
        if (small_number(colon + 1, strlen(colon + 1), COLUMN_NAMES, &c.most) != 0 || c.most == 0u)
            return say(why, why_size, "want NAME=COLUMN:MOST, with 1 to %u different names at most", COLUMN_NAMES);
    } else if (colon != NULL) {
        const char *const second = strchr(colon + 1, ':');
        if (small_number(colon + 1, second != NULL ? (size_t)(second - colon - 1) : strlen(colon + 1), COLUMN_DECIMALS, &c.decimals) != 0)
            return say(why, why_size, "want NAME=COLUMN:DECIMALS, with 0 to %u decimals", COLUMN_DECIMALS);
        if (second != NULL && read_range(&c, second + 1, strlen(second + 1)) != 0)
            return say(why, why_size, "want a range LOW..HIGH, with at most %u decimals and 4294967295 numbers in it", (unsigned)c.decimals);
    }
    cs->c[cs->n++] = c;
    return 0;
}

/* ---- The list in a file */

unsigned char *columns_encode(const struct columns *cs, size_t *size)
{
    size_t names = 0u;
    for (uint32_t i = 0u; i < cs->n; i++) {
        for (uint32_t k = 1u; k <= cs->c[i].names; k++) {
            size_t n = 0u;
            const char *const s = column_text(&cs->c[i], k, &n);
            names += n + (size_t)((const unsigned char *)s - cs->c[i].name_at[k - 1u]);
        }
    }
    const size_t head = COLUMNS_HEAD + cs->n * COLUMNS_RECORD;
    *size = (head + names + 7u) & ~(size_t)7u;
    unsigned char *const out = *size <= COLUMNS_LARGEST ? sys_calloc(1u, *size) : NULL;
    if (out == NULL)
        return NULL;
    store_le(out + 4, cs->n, 4u);
    store_le(out + 8, *size, 4u);
    unsigned char *at = out + head;
    for (uint32_t i = 0u; i < cs->n; i++) {
        const struct column *const c = &cs->c[i];
        unsigned char *const r = out + COLUMNS_HEAD + i * COLUMNS_RECORD, *const first = at;
        for (uint32_t k = 1u; k <= c->names; k++) {
            size_t n = 0u;
            const char *const s = column_text(c, k, &n);
            n += (size_t)((const unsigned char *)s - c->name_at[k - 1u]);
            memcpy(at, c->name_at[k - 1u], n);
            at += n;
        }
        memcpy(r, c->name, strlen(c->name));
        store_le(r + 32, (uint64_t)c->lowest, 8u);
        store_le(r + 40, c->most, 4u);
        store_le(r + 44, c->names, 4u);
        store_le(r + 48, (uint64_t)(at - first), 4u);
        r[52] = c->category ? 2u : 1u;
        r[53] = (unsigned char)c->decimals;
    }
    return out;
}

size_t columns_size(const unsigned char *head)
{
    const uint64_t n = load_le(head + 4, 4u), size = load_le(head + 8, 8u); /* with the 4 zeros behind it */
    return n == 0u || n > COLUMNS_MOST || size % 8u != 0u || size < COLUMNS_HEAD + n * COLUMNS_RECORD || size > COLUMNS_LARGEST ? 0u : (size_t)size;
}

static int compare_names(const unsigned char *a, const unsigned char *b)
{
    const struct column two = {.name_at = (const unsigned char *[]){a, b}};
    size_t m = 0u, n = 0u;
    const char *const s = column_text(&two, 1u, &m), *const t = column_text(&two, 2u, &n);
    const int c = memcmp(s, t, m < n ? m : n);
    return c != 0 ? c : (m > n) - (m < n);
}

int columns_decode(const unsigned char *bytes, size_t size, int sorted, struct columns *cs)
{
    static const unsigned char zero[COLUMNS_RECORD];
    memset(cs, 0, sizeof *cs);
    if (size < COLUMNS_HEAD || columns_size(bytes) != size)
        return -1;
    const uint64_t n = load_le(bytes + 4, 4u);
    const unsigned char *at = bytes + COLUMNS_HEAD + n * COLUMNS_RECORD, *const end = bytes + size;
    int rc = -1;
    for (uint32_t i = 0u; i < n; i++) {
        const unsigned char *const r = bytes + COLUMNS_HEAD + i * COLUMNS_RECORD;
        struct column *const c = &cs->c[i];
        const size_t name = strnlen((const char *)r, COLUMN_NAME);
        c->category = r[52] == 2u;
        c->decimals = r[53];
        c->lowest = (int64_t)load_le(r + 32, 8u);
        c->most = (uint32_t)load_le(r + 40, 4u);
        const uint32_t names = (uint32_t)load_le(r + 44, 4u), text = (uint32_t)load_le(r + 48, 4u);
        if (!name_ok((const char *)r, name) || memcmp(r + name, zero, COLUMN_NAME - name) != 0 || memcmp(r + 54, zero, 10u) != 0 || c->most == 0u ||
            text > (size_t)(end - at) ||
            (c->category ? c->decimals != 0u || c->lowest != 1 || c->most > COLUMN_NAMES || names > c->most
                         : r[52] != 1u || c->decimals > COLUMN_DECIMALS || c->lowest < LOWEST || c->lowest > -LOWEST || names != 0u))
            goto wrong;
        memcpy(c->name, r, name);
        for (uint32_t k = 0u; k < i; k++) {
            if (strcmp(cs->c[k].name, c->name) == 0)
                goto wrong;
        }
        cs->n = i + 1u;
        if (names == 0u) {
            if (text != 0u)
                goto wrong;
            continue;
        }
        c->name_at = sys_malloc(names * sizeof *c->name_at);
        if (c->name_at == NULL) {
            rc = -2;
            goto wrong;
        }
        const unsigned char *const last = at + text;
        for (; c->names < names; c->names++) {
            uint64_t length = 0u;
            c->name_at[c->names] = at;
            if (gpt2_decode_leb128(&at, last, &length) != 0 || length == 0u || length > COLUMN_TEXT || length > (uint64_t)(last - at) ||
                !text_is_plain((const char *)at, (size_t)length) ||
                (sorted && c->names != 0u && compare_names(c->name_at[c->names - 1u], c->name_at[c->names]) >= 0))
                goto wrong;
            at += length;
        }
        if (at != last)
            goto wrong;
    }
    if (end - at >= 8 || memcmp(at, zero, (size_t)(end - at)) != 0 || columns_lay_out(cs) > 64u)
        goto wrong;
    return 0;
wrong:
    columns_free(cs);
    return rc;
}

int columns_sums_fit(const struct columns *cs, uint64_t points)
{
    for (uint32_t i = 0u; i < cs->n; i++) {
        const int64_t lowest = cs->c[i].lowest, highest = lowest + (int64_t)cs->c[i].most - 1;
        const uint64_t most = lowest < 0 && -lowest > highest ? (uint64_t)-lowest : (uint64_t)highest; /* (below 0 the lowest is the farther one) */
        if (points > UINT64_MAX / cs->c[i].most || (most != 0u && points > (uint64_t)INT64_MAX / most))
            return 0;
    }
    return 1;
}

int columns_alike(const struct columns *a, const struct columns *b)
{
    int alike = a->n == b->n;
    for (uint32_t i = 0u; alike && i < a->n; i++) {
        const struct column *const c = &a->c[i], *const d = &b->c[i];
        alike = strcmp(c->name, d->name) == 0 && c->category == d->category && c->decimals == d->decimals && c->lowest == d->lowest && c->most == d->most;
    }
    return alike;
}

struct joined {
    const unsigned char *name;
    uint16_t *number; /* where its number in all files together is wanted */
};

static int by_name(const void *a, const void *b)
{
    return compare_names(((const struct joined *)a)->name, ((const struct joined *)b)->name);
}

void columns_map_free(struct columns_map *map)
{
    for (uint32_t i = 0u; i < COLUMNS_MOST; i++)
        free(map->to[i]);
    memset(map, 0, sizeof *map);
}

int columns_join(const struct columns *const *each, size_t n, struct columns *all, struct columns_map *map, size_t *wrong)
{
    int rc = 0;
    *all = *each[0];
    all->bytes = NULL;
    for (uint32_t i = 0u; i < all->n; i++) {
        all->c[i].names = 0u;
        all->c[i].name_at = NULL;
    }
    memset(map, 0, n * sizeof *map);
    for (size_t f = 1u; rc == 0 && f < n; f++) {
        if (!columns_alike(each[f], each[0])) {
            *wrong = f;
            rc = -1;
        }
    }
    for (uint32_t i = 0u; rc == 0 && i < all->n; i++) {
        struct column *const c = &all->c[i];
        size_t names = 0u, k = 0u;
        for (size_t f = 0u; f < n; f++)
            names += each[f]->c[i].names;
        if (!c->category)
            continue;
        struct joined *const j = sys_malloc((names + 1u) * sizeof *j);
        rc = j == NULL ? -2 : 0;
        for (size_t f = 0u; rc == 0 && f < n; f++) {
            const struct column *const its = &each[f]->c[i];
            uint16_t *const to = map[f].to[i] = sys_malloc((its->names + 1u) * sizeof *to);
            if (to == NULL) {
                rc = -2;
                break;
            }
            to[0] = 0u;
            for (uint32_t m = 0u; m < its->names; m++)
                j[k++] = (struct joined){its->name_at[m], &to[m + 1u]};
        }
        if (rc == 0) {
            qsort(j, names, sizeof *j, by_name);
            uint32_t different = 0u;
            for (k = 0u; k < names; k++)
                different += k == 0u || compare_names(j[k - 1u].name, j[k].name) != 0;
            if (different > c->most) {
                *wrong = i;
                rc = -3;
            } else if (different != 0u && (c->name_at = sys_malloc(different * sizeof *c->name_at)) == NULL) {
                rc = -2;
            }
        }
        for (k = 0u; rc == 0 && k < names; k++) {
            if (k == 0u || compare_names(j[k - 1u].name, j[k].name) != 0)
                c->name_at[c->names++] = j[k].name;
            *j[k].number = (uint16_t)c->names;
        }
        free(j);
    }
    if (rc != 0) {
        for (size_t f = 0u; f < n; f++)
            columns_map_free(&map[f]);
        columns_free(all);
    }
    return rc;
}

int columns_translate(const struct columns *its, const struct columns_map *map, uint64_t *values)
{
    const uint64_t all = *values;
    const uint32_t bits = its->n != 0u ? its->c[0].shift + its->c[0].bits : 0u;
    if (bits < 64u && all >> bits != 0u)
        return -1;
    for (uint32_t i = 0u; i < its->n; i++) {
        const struct column *const c = &its->c[i];
        const uint32_t number = column_number(c, all);
        if (number > column_most(c))
            return -1;
        if (map->to[i] != NULL)
            *values ^= (uint64_t)(number ^ map->to[i][number]) << c->shift;
    }
    return 0;
}

uint32_t column_find(const struct column *c, const char *s, size_t size)
{
    uint32_t lo = 1u, hi = c->names + 1u;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        size_t n = 0u;
        const char *const t = column_text(c, mid, &n);
        int d = memcmp(t, s, n < size ? n : size);
        d = d != 0 ? d : (n > size) - (n < size);
        if (d == 0)
            return mid;
        if (d < 0)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return 0u;
}

const char *column_shown(const char *s, size_t n, char out[COLUMN_SHOWN])
{
    size_t size = n < COLUMN_SHOWN ? n : COLUMN_SHOWN - 1u;
    while (size < n && size > 0u && ((unsigned char)s[size] & 0xC0u) == 0x80u)
        size--;
    for (size_t i = 0u; i < size; i++)
        out[i] = (unsigned char)s[i] < 0x20u || s[i] == 0x7f ? '?' : s[i];
    out[size] = '\0';
    return out;
}

const struct column *columns_named(const struct columns *cs, const char *name, size_t size)
{
    for (uint32_t i = 0u; i < cs->n; i++) {
        if (strlen(cs->c[i].name) == size && memcmp(cs->c[i].name, name, size) == 0)
            return &cs->c[i];
    }
    return NULL;
}

/* ---- Conditions */

void conditions_free(struct conditions *c)
{
    free(c->range);
    memset(c, 0, sizeof *c);
}

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* A name with its %XX decoded. Returns its size, or 0: there can't be such a name. */
static size_t decode_name(const char *s, size_t n, char out[COLUMN_TEXT])
{
    size_t size = 0u;
    for (size_t i = 0u; i < n; i++) {
        char c = s[i];
        if (c == '%') {
            const int high = i + 2u < n ? hex(s[i + 1u]) : -1, low = i + 2u < n ? hex(s[i + 2u]) : -1;
            if (high < 0 || low < 0)
                return 0u;
            c = (char)(high * 16 + low);
            i += 2u;
        }
        if (size == COLUMN_TEXT)
            return 0u;
        out[size++] = c;
    }
    return size;
}

/* As decimal_units(), and what is too large is as large as it gets. */
static int limit_units(const char *s, size_t n, uint32_t decimals, int64_t *units)
{
    const int cut = decimal_units(s, n, decimals, units);
    if (cut != -2)
        return cut;
    *units = s[0] == '-' ? LOWEST : -LOWEST;
    return 0;
}

/* One of a condition's values. Returns 1 and the numbers it allows, 0: none of this file's, or -1: it can't be read. */
static int read_value(const struct column *c, const char *s, size_t n, struct number_range *out, const char **unknown)
{
    if (n == 0u) {
        *out = (struct number_range){0u, 0u};
        return 1;
    }
    if (n == 3u && memcmp(s, "any", 3u) == 0) {
        *out = (struct number_range){1u, c->most};
        return 1;
    }
    if (c->category) {
        char name[COLUMN_TEXT];
        const size_t size = decode_name(s, n, name);
        if (size == 0u)
            return -1;
        const uint32_t number = column_find(c, name, size);
        *unknown = number == 0u && *unknown == NULL ? s : *unknown;
        *out = (struct number_range){number, number};
        return number != 0u;
    }
    size_t dots = n; /* where LOW ends */
    for (size_t i = n - 1u; i-- > 0u;)
        dots = s[i] == '.' && s[i + 1u] == '.' ? i : dots;
    const char *const high = dots == n ? s : s + dots + 2u;
    const size_t high_size = dots == n ? n : n - dots - 2u;
    if (dots != n && high_size != 0u && *high == '.') /* 1...5 */
        return -1;
    int64_t from = c->lowest, to = c->lowest + (int64_t)(c->most - 1u), units = 0, first[2] = {INT64_MIN, INT64_MIN}, last[2] = {INT64_MAX, INT64_MAX};
    if (dots != 0u) { /* the first multiple that isn't below LOW */
        const int cut = limit_units(s, dots, c->decimals, &units);
        if (cut == -1)
            return -1;
        first[1] = units;
        units += cut > 0 && s[0] != '-';
        from = units > from ? units : from;
        (void)limit_units(s, dots, COLUMN_DECIMALS, &first[0]);
    }
    if (high_size != 0u) {
        const int cut = limit_units(high, high_size, c->decimals, &units);
        if (cut == -1)
            return -1;
        last[1] = units;
        units -= cut > 0 && high[0] == '-';
        to = units < to ? units : to;
        (void)limit_units(high, high_size, COLUMN_DECIMALS, &last[0]);
    }
    if (first[0] > last[0] || first[1] > last[1]) /* the wrong way round, seen closely, or from so far away that huge numbers can be told apart */
        return -1;
    if (from > to)
        return 0;
    *out = (struct number_range){(uint32_t)(from - c->lowest) + 1u, (uint32_t)(to - c->lowest) + 1u};
    return 1;
}

static int by_first(const void *a, const void *b)
{
    const struct number_range *const x = a, *const y = b;
    return (x->lo > y->lo) - (x->lo < y->lo);
}

int conditions_read(const struct columns *cs, const char *text, struct conditions *out, const char **unknown, char *why, size_t why_size)
{
    char shown[COLUMN_SHOWN];
    size_t most = 1u;
    for (const char *p = text; *p != '\0'; p++)
        most += *p == ',' || *p == ';';
    *out = (struct conditions){.range = sys_malloc(most * sizeof *out->range)};
    *unknown = NULL;
    if (out->range == NULL)
        return -2;
    uint32_t used = 0u;
    for (const char *p = text;;) {
        const size_t size = strcspn(p, ";"), name = strcspn(p, ":;");
        const struct column *const c = columns_named(cs, p, name);
        if (c == NULL || name == size) {
            say(why, why_size, name == size ? "where wants COLUMN:VALUE, like type:Tanker,Cargo;speed:0.5..12" : "where: the points have no column '%s'", column_shown(p, name, shown));
            goto wrong;
        }
        for (uint32_t i = 0u; i < out->n; i++) {
            if (out->at[i].column == c) {
                say(why, why_size, "where: %s is there twice; put all its values behind one ':'", c->name);
                goto wrong;
            }
        }
        const uint32_t first = used;
        for (const char *v = p + name + 1u, *const end = p + size;;) {
            const size_t n = strcspn(v, ",;"); /* ends at `end` at the latest */
            const int got = read_value(c, v, n, &out->range[used], unknown);
            if (got < 0) {
                say(why, why_size, c->category ? "where: '%s' can't be a name of %s" : "where: '%s' is no number and no LOW..HIGH for %s", column_shown(v, n, shown), c->name);
                goto wrong;
            }
            used += (uint32_t)got;
            v += n;
            if (v == end)
                break;
            v++;
        }
        qsort(out->range + first, used - first, sizeof *out->range, by_first);
        uint32_t last = first; /* ranges that touch become one */
        for (uint32_t i = first; i < used; i++) {
            if (i > first && out->range[i].lo <= (uint64_t)out->range[last - 1u].hi + 1u) {
                if (out->range[i].hi > out->range[last - 1u].hi)
                    out->range[last - 1u].hi = out->range[i].hi;
            } else {
                out->range[last++] = out->range[i];
            }
        }
        used = last;
        out->at[out->n].column = c;
        out->at[out->n].first = first;
        out->at[out->n++].ranges = last - first;
        p += size;
        if (*p == '\0')
            return 0;
        p++;
    }
wrong:
    conditions_free(out);
    return -1;
}
