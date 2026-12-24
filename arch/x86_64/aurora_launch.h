/* Starts other programs from an Aurora application (aurora_launch.c). The program is detached: it is no child of the caller. */
#ifndef AURORA_LAUNCH_H
#define AURORA_LAUNCH_H
#include <stdbool.h>
struct builtin_app { const char *name, *label, *detail; int icon; };        /* name: the argument of aurora-app */
const struct builtin_app* builtin_app(const char* name);                    /* NULL: there is none */
int app_icon_named(const char* label);                                      /* the icon of the program a notification names, -1: unknown */
bool app_start(const char* folder, char* const argv[]);     /* folder NULL: the current one. false: errno tells why */
bool app_start_entry(char* const argv[]);                    /* a .desktop entry's program: with Aurora's X display for X11-only ones */
bool app_start_aurora(const char* name, const char* argument);      /* another built-in application */
bool app_start_browser(const char* path);                   /* a local file (PDF, web page, film, music) in the web browser; false: none installed */
bool app_open_chosen(const char* path);                     /* with the program the user chose for its type (Default Apps); false: none */
bool app_open_document(const char* path);                   /* a PDF, film, song or web page: Preview, Media Player or the browser */
int app_open_file(const char* path);                         /* aurora-app open PATH: with the right application; the exit status */
#endif
