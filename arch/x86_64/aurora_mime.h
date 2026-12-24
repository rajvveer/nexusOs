/* File types and default applications (aurora_mime.c): what Files' Open / Open With, `aurora-app open` (xdg-open for
 * local files) and System Settings > Default Apps use.
 *   type:       by extension, else by content (magic numbers; text when the first 4 KiB are valid UTF-8 without NULs)
 *   candidates: Aurora's own applications (Preview, Media Player, Text Editor, Notes, Archive Utility, Files) and the
 *               installed ones - the .desktop files of /usr/share/applications and ~/.local/share/applications with
 *               that type (or its "major/" wildcard) in MimeType=
 *   default:    [Default Applications] of ~/.config/mimeapps.list, then /usr/share/applications/mimeapps.list (the
 *               freedesktop.org MIME-actions specification), then the first candidate
 * Launching runs the Exec= line (field codes %f %F %u %U replaced by the path, %i %c %k dropped) detached. */
#ifndef AURORA_MIME_H
#define AURORA_MIME_H
#include <stdbool.h>
#include <stddef.h>

struct aurora_mime_app { char id[96]; char name[96]; char exec[512]; };

const char* aurora_mime_type(const char* path);   /* "image/png", ..., "application/octet-stream" (static strings) */
int aurora_mime_candidates(const char* type, struct aurora_mime_app* out, int max);
bool aurora_mime_default(const char* type, struct aurora_mime_app* app);   /* false: nothing handles it */
bool aurora_mime_find(const char* id, struct aurora_mime_app* app);
bool aurora_mime_set_default(const char* type, const char* id);           /* ~/.config/mimeapps.list */
bool aurora_mime_user_default(const char* type, char* id, size_t size);  /* only the user's own choice */
long aurora_mime_launch(const struct aurora_mime_app* app, const char* path);   /* the child's pid, or -1 */
int aurora_mime_open_cli(const char* path);       /* aurora-app open PATH: exit status as xdg-open's (0, 3 none, 4 failed) */
#endif
