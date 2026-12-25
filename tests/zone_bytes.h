/* zone_bytes.h: writes a .gpzone for the tests in C, and tells what is in a zone, without the program's help (docs/FORMAT.md 8). */
#ifndef ZONE_BYTES_H
#define ZONE_BYTES_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <zlib.h>

__extension__ typedef __int128 wide;

/* a * b, which fits. (Clang checks a product of two signed numbers with a function that Linux's libraries don't have.) */
static inline wide product(wide a, wide b)
{
    return (wide)((__uint128_t)a * (__uint128_t)b);
}

#ifdef GPSTILES_LIBFUZZER /* a fuzzer needn't watch what checks the program */
#define UNWATCHED __attribute__((no_sanitize("coverage")))
#else
#define UNWATCHED
#endif

struct corner {
    uint32_t zone, polygon, ring, x, y;
};

static inline void put_le(unsigned char *p, uint64_t v, size_t bytes)
{
    for (size_t i = 0u; i < bytes; i++)
        p[i] = (unsigned char)(v >> (8u * i));
}

static inline uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline size_t put_leb(unsigned char *p, uint64_t v)
{
    size_t n = 0u;
    for (; v > 127u; v >>= 7)
        p[n++] = (unsigned char)(v | 128u);
    p[n++] = (unsigned char)v;
    return n;
}

static inline size_t put_name(unsigned char *p, const char *s)
{
    const size_t n = put_leb(p, strlen(s));
    memcpy(p + n, s, strlen(s));
    return n + strlen(s);
}

static inline uint64_t zigzag(uint32_t v, uint32_t before)
{
    return v >= before ? 2u * (uint64_t)(v - before) : 2u * (uint64_t)(before - v) - 1u;
}

/* Puts the right checksums into a .gpzone. */
static inline void seal_zones(unsigned char *f, size_t size)
{
    const uint32_t names = get32(f + 28);
    put_le(f + 36, crc32(0u, f + 64, names), 4u);
    put_le(f + 40, crc32(0u, f + 64 + names, (uInt)(size - 64u - names)), 4u);
    put_le(f + 60, crc32(0u, f, 60u), 4u);
}

/* The zones with these corners, ring after ring, as a .gpzone in f. Returns its size. Without corners a zone has no area. */
static inline size_t zone_bytes(const struct corner *corner, size_t corners, uint32_t zones, const char *(*id_of)(uint32_t), const char *(*name_of)(uint32_t),
                                unsigned char *f)
{
    size_t at = 64u, i = 0u;
    uint32_t polygons = 0u, rings = 0u, x = 0u, y = 0u;
    memset(f, 0, 64u);
    for (uint32_t z = 0u; z < zones; z++) {
        at += put_name(f + at, id_of(z));
        at += put_name(f + at, name_of(z));
    }
    const size_t shapes = at;
    for (uint32_t z = 0u; z < zones; z++) {
        uint32_t n = 0u;
        for (size_t j = i; j < corners && corner[j].zone == z; j++)
            n = corner[j].polygon + 1u;
        at += put_leb(f + at, n);
        for (uint32_t p = 0u; p < n; p++, polygons++) {
            uint32_t r = 0u;
            for (size_t j = i; j < corners && corner[j].zone == z && corner[j].polygon == p; j++)
                r = corner[j].ring + 1u;
            at += put_leb(f + at, r);
            for (uint32_t k = 0u; k < r; k++, rings++) {
                size_t end = i;
                while (end < corners && corner[end].zone == z && corner[end].polygon == p && corner[end].ring == k)
                    end++;
                at += put_leb(f + at, end - i);
                for (; i < end; i++) {
                    at += put_leb(f + at, zigzag(corner[i].x, x));
                    at += put_leb(f + at, zigzag(corner[i].y, y));
                    x = corner[i].x;
                    y = corner[i].y;
                }
            }
        }
    }
    memcpy(f, "GPSZONE1\1", 9u);
    put_le(f + 12, zones, 4u);
    put_le(f + 16, polygons, 4u);
    put_le(f + 20, rings, 4u);
    put_le(f + 24, corners, 4u);
    put_le(f + 28, shapes - 64u, 4u);
    put_le(f + 32, at - shapes, 4u);
    seal_zones(f, at);
    return at;
}

/* Is (x, y) in the polygon whose corners are corner[first..end), or on its edge? */
UNWATCHED static inline int in_polygon(const struct corner *corner, size_t first, size_t end, uint32_t x, uint32_t y)
{
    int in = 0;
    size_t start = first;
    for (size_t i = first; i < end; i++) {
        const int last = i + 1u == end || corner[i + 1u].ring != corner[i].ring;
        const struct corner *a = &corner[i], *b = &corner[last ? start : i + 1u];
        if (last)
            start = i + 1u;
        const wide side = product((wide)b->x - a->x, (wide)y - a->y) - product((wide)b->y - a->y, (wide)x - a->x);
        if (side == 0 && (x <= a->x || x <= b->x) && (x >= a->x || x >= b->x) && (y <= a->y || y <= b->y) && (y >= a->y || y >= b->y))
            return 1;
        if ((a->y <= y) != (b->y <= y))
            in ^= (side > 0) == (b->y > a->y);
    }
    return in;
}

#endif
