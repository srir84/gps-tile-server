/* unpack.h: the map page, Leaflet and the command line's help lie in the program packed about a fifth smaller than zlib can (step 48). */
#ifndef UNPACK_H
#define UNPACK_H

#include <stddef.h>

/* The first n bytes of what tools/pack.c packed into these `size` bytes, and a 0 behind them. Whoever calls it frees them. NULL: no memory.
 * All 300 KB take about 0.15 s and 13 MB. */
char *unpack(const unsigned char *packed, size_t size, size_t n);

#endif
