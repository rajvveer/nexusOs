/* Aurora's second set of default applications (desk3, wave 3 round 2), all inside /bin/aurora-app:
 *   aurora-app preview [FILE...]        Preview: images (PNG, JPEG, GIF, BMP, TGA, PNM, WebP) and PDF (poppler's pdftoppm)
 *   aurora-app player [FILE|FOLDER...]  Media Player: audio and video through FFmpeg's libraries (media_install.py player)
 *   aurora-app diskutil                 Disk Utility: disks, partitions, format, check, mount, eject, LUKS
 *   aurora-app archive [ARCHIVE]        Archive Utility: zip, tar, tar.gz, tar.xz, tar.zst (aurora_archive.h)
 *   aurora-app textedit [FILE...]       Text Editor: tabs, encodings, line endings, find and replace
 * and command-line modes that open no window (aurora_apps2_cli):
 *   aurora-app open PATH                the default application of PATH's type (aurora_mime.h), like xdg-open
 *   aurora-app archive --extract ARCHIVE [--to FOLDER] | --compress OUT.zip|.tar[.gz|.xz|.zst] PATH...
 *   aurora-app diskutil-helper ...      Disk Utility's privileged half (run as root: aurora_diskutil.c)
 * Every application prints "[64] AURORA <APP> ..." lines for tests. */
#ifndef AURORA_APPS2_H
#define AURORA_APPS2_H
#include <stdbool.h>
#include <stdint.h>

#define AURORA_ACTION_PREVIEW  152   /* desktop.c registry: Launchpad and Spotlight */
#define AURORA_ACTION_PLAYER   153
#define AURORA_ACTION_DISKUTIL 154
#define AURORA_ACTION_ARCHIVE  155
#define AURORA_ACTION_TEXTEDIT 156

/* aurora_app.c: what these applications need beyond window_create's ASCII keys */
enum { AURORA_APP_CTRL = 1, AURORA_APP_SHIFT = 2, AURORA_APP_ALT = 4 };
void aurora_app_set_key_hook(bool (*hook)(uint32_t sym, uint32_t ch, unsigned mods));   /* true: consumed (keysym, UTF-32) */
void aurora_app_set_tick(bool (*tick)(void));          /* every loop (<= 50 ms); true: redraw */
void aurora_app_set_scroll(void (*scroll)(int direction));
void aurora_app_set_wake_fd(int fd);                   /* readable: the loop wakes, drains it and redraws */
void aurora_app_set_fullscreen(bool on);
bool aurora_app_fullscreen(void);
void aurora_app_set_title(const char* title);
void aurora_child_disconnect(void);                    /* in a forked child: drop the parent's Wayland connection */

bool aurora_apps2_known(const char* app);
bool aurora_apps2_multi(const char* app);              /* takes more than one argument */
int aurora_apps2_open(const char* app, int argc, char** argv);   /* the window, or < 0 */
int aurora_apps2_cli(int argc, char** argv);           /* a command-line mode's exit status, or -1: not one */

/* the applications (aurora_preview.c, aurora_player.c, aurora_diskutil.c, aurora_archive_app.c, aurora_textedit.c) */
int aurora_preview_open(int argc, char** argv);
int aurora_player_open(int argc, char** argv);
int aurora_player_probe(const char* path);          /* aurora-app player --probe FILE */
int aurora_diskutil_open(void);
int aurora_diskutil_helper(int argc, char** argv);
int aurora_archive_open(int argc, char** argv);
int aurora_archive_cli(int argc, char** argv);
int aurora_textedit_open(int argc, char** argv);
#endif
