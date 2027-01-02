/* www.h: the command line's help, the map page and Leaflet (www/), as tools/embed.sh packs them into the program (unpack.h). */
#ifndef WWW_H
#define WWW_H

#include <stddef.h>
#include <stdint.h>

struct www_file {
    char path[24];     /* URL path: "/" for www/index.html, "/leaflet/leaflet.js", ... */
    char type[32];     /* Content-Type */
    char etag[24];     /* of its bytes */
    uint32_t at, size; /* where it lies among the unpacked bytes */
};

extern const struct www_file www_files[];
extern const size_t www_file_count;
extern const size_t www_help_size; /* src/help.txt, the first of the unpacked bytes: what `gpstiles help` prints */
extern const size_t www_size;      /* of all of them */
extern const unsigned char www_packed[];
extern const size_t www_packed_size;

#endif
