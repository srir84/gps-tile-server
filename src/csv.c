/* csv.c: exported points as the lines of a CSV file (csv.h). */
#include "csv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "geo.h"
#include "ztable.h"

struct line {
    char *out;
    size_t room, used;
    int full;
};

static void put(struct line *l, const char *s, size_t n)
{
    if (n > l->room - l->used) {
        l->full = 1;
        return;
    }
    memcpy(l->out + l->used, s, n);
    l->used += n;
}

/* A place in degrees, with so many decimals that whoever reads them finds the same unit of the map again, and one that lies in the box. */
static void put_degrees(struct line *l, double v, double low, double high, uint32_t unit, uint32_t (*to_unit)(double))
{
    char text[64];
    int n = 0;
    v = v < low ? low : v > high ? high : v;
    for (int decimals = 9; decimals <= 30; decimals++) {
        n = snprintf(text, sizeof text, "%.*f", decimals, v);
        const double back = strtod(text, NULL);
        if (back >= low && back <= high && to_unit(back) == unit)
            break;
    }
    put(l, text, (size_t)n);
}

/* A name, in quotes if it needs them. */
static void put_name(struct line *l, const char *s, size_t n)
{
    const int quotes = memchr(s, ',', n) != NULL || memchr(s, '"', n) != NULL;
    if (quotes)
        put(l, "\"", 1u);
    for (size_t i = 0u; i < n; i++) {
        if (s[i] == '"')
            put(l, "\"", 1u);
        put(l, s + i, 1u);
    }
    if (quotes)
        put(l, "\"", 1u);
}

size_t csv_line(const struct csv_form *form, const struct area_row *row, char *out, size_t room)
{
    const struct area_box *const b = form->box;
    struct line l = {out, room, 0u, 0};
    char text[DECIMAL_TEXT + 32];
    size_t n = 0u;
    if (row == NULL) {
        put(&l, "lon,lat", 7u);
    } else {
        put_degrees(&l, geo_lon(row->x + 0.5), b->west == 180.0 ? -180.0 : b->west, b->east, row->x, geo_world_x);
        put(&l, ",", 1u);
        put_degrees(&l, geo_lat(row->y + 0.5), b->south, b->north, row->y, geo_world_y);
    }
    if (form->times && row == NULL) {
        put(&l, ",time_utc", 9u);
    } else if (form->times) {
        put(&l, ",", 1u);
        put(&l, text, (size_t)text_utc(row->time, text, sizeof text));
    }
    for (uint32_t i = 0u; form->values != NULL && i < form->values->n; i++) {
        const struct column *const c = &form->values->c[i];
        const uint32_t number = row != NULL ? column_number(c, row->values) : 0u;
        put(&l, ",", 1u);
        if (row == NULL) {
            put(&l, c->name, strlen(c->name));
        } else if (number != 0u && c->category) {
            const char *const name = column_text(c, number, &n);
            put_name(&l, name, n);
        } else if (number != 0u) {
            put(&l, text, decimal_text(c->lowest + (int64_t)number - 1, c->decimals, text));
        } /* and nothing for a point without a value */
    }
    put(&l, "\n", 1u);
    return l.full ? 0u : l.used;
}
