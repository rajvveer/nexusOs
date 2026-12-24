/* Files' search and thumbnails (aurora_files_more.c), used by aurora_extra.c's Files.
 * Thumbnails: pictures (by extension, at most 32 MiB) are decoded once through aurora_image.h into a 128-pixel copy kept
 * in a small in-memory cache (path, size and modification time; least recently used out); at most a few new ones are
 * decoded per frame so a folder of photos stays responsive (files_thumb_pending asks for another frame).
 * Search: below a folder, by name (case-insensitive) and by content (text files up to 4 MiB: no NUL in their first
 * 4 KiB), hidden folders, /proc, /sys and /dev skipped, links not followed, at most 500 results, 30000 entries or 4 s. */
#ifndef AURORA_FILES_MORE_H
#define AURORA_FILES_MORE_H
#include <stdbool.h>
#include <stddef.h>

bool files_thumb(const char* full, int x, int y, int box);   /* false: not a picture (draw an icon instead) */
void files_thumb_frame(void);                                /* a new frame: the decode budget again */
bool files_thumb_pending(void);
unsigned files_thumb_count(void);                            /* thumbnails decoded so far */
bool files_is_picture(const char* name);
/* results: malloc'd relative paths (free each and the array); returns the count; *partial when a limit stopped it */
size_t files_search(const char* root, const char* query, char*** results, bool* partial, size_t* content_hits);
#endif
