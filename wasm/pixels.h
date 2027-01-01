/* pixels.h: how many points are in each pixel of the tiles that were asked for last, of datasets on a server (step 45). The page's
 * view, and a pixel under the mouse, are boxes of whole pixels: their points can be counted in tiles that are here already. The
 * edges of a box among the points themselves would have to be fetched first, megabytes for a view of a big dataset.
 * remote_tile() and remote_count() of answer.h are here. */
#ifndef PIXELS_H
#define PIXELS_H

#include "answer.h"

void pixels_forget(const struct source *src);

#endif
