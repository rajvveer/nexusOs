/* What Files and the open/save dialogs share: kinds of files, their icons, texts for sizes and dates, the sidebar. */
#ifndef AURORA_FILEKIT_H
#define AURORA_FILEKIT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
enum file_kind { KIND_FOLDER, KIND_IMAGE, KIND_AUDIO, KIND_VIDEO, KIND_ARCHIVE, KIND_PACKAGE, KIND_WINDOWS, KIND_ANDROID, KIND_PDF, KIND_OFFICE, KIND_WEB, KIND_CODE, KIND_TEXT,
                 KIND_PROGRAM, KIND_FONT, KIND_DISK, KIND_FILE };
enum file_kind file_kind(const char* name, mode_t mode);        /* by name and permissions, without reading the file */
const char* file_kind_name(enum file_kind kind, const char* name);
void file_icon(enum file_kind kind, const char* name, int x, int y, int size);  /* folders with a known name carry its symbol */
void file_size_text(char* out, size_t n, int64_t bytes);
void file_date_text(char* out, size_t n, int64_t seconds);
int file_order(const char* a, const char* b);                   /* case-insensitive, numbers by value */
const char* file_home(void);
void file_user_folders(void);                                   /* creates Documents, Pictures, ... once and names them in user-dirs.dirs */
/* Sidebar: x..x+w, from y to bottom. Ids are first_id + index; file_side_path() translates an index. Drive i has its eject button at
 * first_id + 40 + i. trash: show the Trash. */
#define FILE_SIDE_EJECT 40
void file_side_draw(int first_id, int x, int y, int w, int bottom, const char* current, bool trash, int drop_id);
bool file_side_path(int index, char* out, size_t n);
#endif
