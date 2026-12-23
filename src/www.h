/* www.h: the map page and Leaflet (www/), compiled in by tools/embed.sh and served by server.c. */
#ifndef WWW_H
#define WWW_H

#include <stddef.h>

struct www_file {
    const char *path; /* URL path: "/" for www/index.html, "/leaflet/leaflet.js", ... */
    const char *type; /* Content-Type */
    const unsigned char *data; /* zlib-compressed payload when zsize > 0, else raw bytes */
    size_t size;               /* exact uncompressed length in bytes */
    size_t zsize;              /* compressed byte length in data[] (0 if uncompressed) */
};

extern const struct www_file www_files[];
extern const size_t www_file_count;
extern const struct www_file www_help; /* src/help.txt, what `gpstiles help` prints: not a page */

#endif
