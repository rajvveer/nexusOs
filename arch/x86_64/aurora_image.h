/* Images for Preview and Files' thumbnails (aurora_image.c).
 * Decoding: stb_image (Debian's libstb-dev header compiled in: PNG, JPEG incl. progressive, GIF first frame, BMP, TGA,
 * PSD, PNM) and libwebp.so.7 when installed (WebP). Files over AURORA_IMAGE_MAX_BYTES or pictures over
 * AURORA_IMAGE_MAX_PIXELS are refused before decoding (stb reads the header only).
 * PDF: poppler's pdfinfo/pdftoppm (media_install.py documents) as separate programs, with a time limit; a page is
 * rendered to a PNG in a private temporary folder and decoded like any image.
 * Writing: PNG (zlib) and a one-page PDF holding the picture (Preview's Export as PDF). */
#ifndef AURORA_IMAGE_H
#define AURORA_IMAGE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AURORA_IMAGE_MAX_BYTES (256u << 20)
#define AURORA_IMAGE_MAX_PIXELS (64u << 20)
struct aurora_image { uint32_t* px; int w, h; bool alpha; char format[16]; };   /* px: 0xAARRGGBB, w*h, malloc'd */

bool aurora_image_load(const char* path, struct aurora_image* out, char* why, size_t why_size);
bool aurora_image_thumbnail(const char* path, int max_side, struct aurora_image* out);   /* scaled down copy */
void aurora_image_free(struct aurora_image* image);
bool aurora_image_rotate(struct aurora_image* image, bool clockwise);
bool aurora_image_scale(const struct aurora_image* in, int w, int h, struct aurora_image* out);
bool aurora_image_save_png(const struct aurora_image* image, const char* path);
bool aurora_image_save_pdf(const struct aurora_image* image, const char* path);   /* A4-free: page = picture at 72 dpi */
bool aurora_image_is_pdf(const char* path);
bool aurora_pdf_available(void);
/* pages and the first page's size in points; false when poppler is missing or the file is no readable PDF */
bool aurora_pdf_info(const char* path, int* pages, double* width_pt, double* height_pt, char* why, size_t why_size);
bool aurora_pdf_render(const char* path, int page, int dpi, struct aurora_image* out, char* why, size_t why_size);
#endif
