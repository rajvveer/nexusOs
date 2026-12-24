/* The Trash (aurora_trash.c): freedesktop.org Trash specification in ~/.local/share/Trash, used by Files. */
#ifndef AURORA_TRASH_H
#define AURORA_TRASH_H
#include <dirent.h>
#include <stdbool.h>
#include <stddef.h>
bool aurora_trash_folder(char* out, size_t size);          /* .../Trash/files (created) */
bool aurora_trash_contains(const char* folder);            /* folder is the Trash's files folder */
int aurora_trash_move(const char* path, char* name, size_t name_size);   /* 0, or -1 + errno (EXDEV: another file system) */
int aurora_trash_restore(const char* name, char* restored, size_t size); /* back to its original path (EEXIST: occupied) */
int aurora_trash_delete(const char* name);                 /* for good */
int aurora_trash_empty(void);                              /* items deleted, or -1 */
#endif
