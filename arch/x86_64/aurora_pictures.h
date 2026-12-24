/* Picture files for the Aurora applications: decoding (gdk-pixbuf, loaded at run time) and a thumbnail cache filled by a
 * worker thread. Pixels are 0xAARRGGBB, not premultiplied. */
#ifndef AURORA_PICTURES_H
#define AURORA_PICTURES_H
#include <stdbool.h>
#include <stdint.h>
struct picture { uint32_t* pixels; int w, h, full_w, full_h; const char* format; };
/* max_side > 0: scaled down to fit into max_side x max_side while decoding. NULL on success, else what went wrong. Free pixels. */
const char* picture_load(const char* path, int max_side, struct picture* out);
bool picture_save_png(const char* path, const uint32_t* pixels, int w, int h, bool alpha);
/* A thumbnail of the file as it was at mtime: NULL while it is made (thumbs_ready() then reports it) or when there is none. */
const struct picture* picture_thumb(const char* path, int64_t mtime, int side);
bool thumbs_ready(void);        /* true once when new thumbnails arrived */
bool thumbs_busy(void);
/* Draws a picture into logical window coordinates, averaged when it shrinks. src_*: the part of the picture shown. */
void picture_draw(const struct picture* p, double src_x, double src_y, double src_w, double src_h, int x, int y, int w, int h, int radius);
#endif
