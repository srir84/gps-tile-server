/* unpack.h: the map page, Leaflet and the command line's help lie in the program packed about a third smaller than zlib can (steps 48 and 51). */
#ifndef UNPACK_H
#define UNPACK_H

#include <stddef.h>

/* The first n bytes of what tools/pack.c packed into these `size` bytes, and a 0 behind them. Whoever calls it frees them. NULL: no memory.
 * All 360 KB take about 0.3 s and 35 MB. */
char *unpack(const unsigned char *packed, size_t size, size_t n);

#endif
