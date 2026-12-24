#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "aurora_filekit.h"
#include "aurora_places.h"
#include "aurora_trash.h"
#include "aurora_ui.h"

static const struct { const char* endings; enum file_kind kind; } ENDINGS[] = {
    {".png.jpg.jpeg.gif.bmp.webp.svg.ico.tif.tiff.heic.avif.", KIND_IMAGE}, {".mp3.wav.flac.ogg.opus.m4a.aac.wma.mid.", KIND_AUDIO}, {".mp4.mkv.webm.mov.avi.m4v.wmv.mpg.mpeg.3gp.", KIND_VIDEO},
    {".zip.rar.tar.gz.tgz.xz.txz.bz2.zst.7z.", KIND_ARCHIVE}, {".deb.", KIND_PACKAGE}, {".exe.msi.lnk.bat.cmd.", KIND_WINDOWS}, {".apk.", KIND_ANDROID}, {".pdf.", KIND_PDF},
    {".doc.docx.odt.rtf.xls.xlsx.ods.csv.ppt.pptx.odp.", KIND_OFFICE}, {".html.htm.xhtml.url.", KIND_WEB},
    {".c.h.cpp.hpp.cc.rs.go.py.js.ts.jsx.tsx.java.kt.sh.asm.s.css.json.xml.yml.yaml.toml.ini.conf.php.rb.lua.sql.cmake.mk.", KIND_CODE}, {".txt.md.log.nfo.text.rst.tex.", KIND_TEXT},
    {".ttf.otf.woff.woff2.pfb.", KIND_FONT}, {".iso.img.qcow2.vdi.vmdk.squashfs.", KIND_DISK}, {".appimage.run.", KIND_PROGRAM}};
enum file_kind file_kind(const char* name, mode_t mode) {
    if (S_ISDIR(mode)) return KIND_FOLDER;
    const char* dot = strrchr(name, '.');
    if (dot && dot != name && dot[1] && strlen(dot) < 12) { char key[16]; snprintf(key, sizeof(key), "%s.", dot); for (unsigned i = 0; i < sizeof(ENDINGS) / sizeof(*ENDINGS); i++) if (strcasestr(ENDINGS[i].endings, key)) return ENDINGS[i].kind; }
    if (!S_ISREG(mode)) return KIND_FILE;
    return mode & 0111 ? KIND_PROGRAM : !dot || dot == name ? KIND_TEXT : KIND_FILE;
}
const char* file_kind_name(enum file_kind kind, const char* name) {
    static const char* const names[] = {"Folder", "Picture", "Music", "Video", "Archive", "Linux package", "Windows program", "Android app", "PDF document", "Office document", "Web page", "Source code", "Text", "Program", "Font", "Disk image", "File"};
    static char text[24]; const char* dot = name ? strrchr(name, '.') : NULL;
    if (dot && dot != name && strlen(dot) > 1 && strlen(dot) < 7 && (kind == KIND_IMAGE || kind == KIND_AUDIO || kind == KIND_VIDEO || kind == KIND_ARCHIVE || kind == KIND_FILE)) {
        int n = 0; for (const char* p = dot + 1; *p && n < 8; p++) text[n++] = (char)toupper((unsigned char)*p);
        snprintf(text + n, sizeof(text) - (size_t)n, " %s", kind == KIND_IMAGE ? "picture" : kind == KIND_AUDIO ? "audio" : kind == KIND_VIDEO ? "video" : kind == KIND_ARCHIVE ? "archive" : "file"); return text;
    }
    return kind < sizeof(names) / sizeof(*names) ? names[kind] : names[KIND_FILE];
}
static int folder_glyph(const char* name) {
    static const struct { const char* name; int glyph; } known[] = {{"Downloads", G_DOWNLOAD}, {"Documents", G_TEXT}, {"Pictures", G_IMAGE}, {"Music", G_MUSIC}, {"Videos", G_VIDEO}, {"Desktop", G_DISPLAY}, {"Applications", G_GRID}, {"Games", G_GAME}, {"home", G_USERS}, {"drive_c", G_WINDOWS}, {"Android", G_PHONE}};
    for (unsigned i = 0; i < sizeof(known) / sizeof(*known); i++) if (name && !strcasecmp(name, known[i].name)) return known[i].glyph;
    return 0;
}
void file_icon(enum file_kind kind, const char* name, int x, int y, int size) {
    static const struct { uint32_t tone; int glyph; } look[] = {{0x4A9BF5, G_FOLDER}, {0x34C77B, G_IMAGE}, {0xFF5E7E, G_MUSIC}, {0x9B6BFF, G_VIDEO}, {0xE0A030, G_ARCHIVE}, {0xD8543C, G_PACKAGE}, {0x2F9BEF, G_WINDOWS}, {0x2FB565, G_PHONE}, {0xF0483E, G_TEXT},
        {0x2B7DE9, G_TEXT}, {0xF28A2E, G_GLOBE}, {0x38B6C8, G_TERMINAL}, {0x8E949F, G_TEXT}, {0x5B6270, G_TERMINAL}, {0xA2845E, G_TYPE}, {0x7D8594, G_DISK}, {0x8E949F, G_FILE}};
    if (kind == KIND_FOLDER) {
        int w = size, h = size * 78 / 100, top = y + (size - h) / 2, r = size >= 40 ? size / 11 : size >= 28 ? 4 : 3; const char* leaf = name ? strrchr(name, '/') : NULL; int glyph = folder_glyph(leaf ? leaf + 1 : name);
        ui_box(x, top, w * 46 / 100, h / 2, r, 0x3478C9); ui_box(x, top + h * 12 / 100, w, h * 88 / 100, r, 0x3B86DC); ui_grad(x, top + h * 25 / 100, w, h - h * 25 / 100, r, 0x7DBEFF, 0x4C9CF4);
        if (glyph && size >= 28) ui_glyph(glyph, x + (w - size * 36 / 100) / 2, top + h * 25 / 100 + (h * 75 / 100 - size * 36 / 100) / 2, size * 36 / 100, 0x2A6CBB);
        return;
    }
    uint32_t tone = look[kind].tone; int glyph = look[kind].glyph;
    if (size < 30) { ui_grad(x, y, size, size, size / 4, ui_shade(tone, 10), ui_shade(tone, -12)); int g = size * 68 / 100; ui_glyph(glyph, x + (size - g) / 2, y + (size - g) / 2, g, 0xFFFFFF); return; }
    int w = size * 76 / 100, h = size, left = x + (size - w) / 2, r = size / 12;
    ui_tint(left - 1, y + 1, w + 2, h, r + 1, 0, 50); ui_grad(left, y, w, h, r, 0xFCFCFE, 0xE4E6EC); int g = size * 38 / 100; ui_glyph(glyph, left + (w - g) / 2, y + h * 38 / 100 - g / 2, g, tone);
    const char* dot = name ? strrchr(name, '.') : NULL; char text[6]; int n = 0; if (dot && dot != name) for (const char* p = dot + 1; *p && n < 4; p++) text[n++] = (char)toupper((unsigned char)*p);
    text[n] = 0; if (size >= 44) { int band = size / 5; ui_box(left + w / 8, y + h - band - size / 10, w - w / 4, band, band / 3, n ? tone : 0xD0D3DA); if (n) ui_txt_c(left + w / 2, y + h - size / 10 - band / 2, text, band * 78 / 100, 1, 0xFFFFFF); }
}
void file_size_text(char* out, size_t n, int64_t bytes) {
    static const char* const units[] = {"KB", "MB", "GB", "TB"}; if (bytes < 1000) { snprintf(out, n, "%lld bytes", (long long)bytes); return; }
    double v = (double)bytes; int u = -1; do { v /= 1000; u++; } while (v >= 999.5 && u < 3); snprintf(out, n, v < 9.95 ? "%.1f %s" : "%.0f %s", v, units[u]);
}
void file_date_text(char* out, size_t n, int64_t seconds) {
    time_t t = (time_t)seconds, now = time(NULL); struct tm a, b; if (seconds <= 0) { snprintf(out, n, "-"); return; } localtime_r(&t, &a); localtime_r(&now, &b); char clock[16]; strftime(clock, sizeof(clock), "%H:%M", &a);
    struct tm noon_a = a, noon_b = b; noon_a.tm_hour = noon_b.tm_hour = 12; noon_a.tm_min = noon_b.tm_min = noon_a.tm_sec = noon_b.tm_sec = 0; long days = (long)((mktime(&noon_b) - mktime(&noon_a) + 43200) / 86400);
    if (days == 0) snprintf(out, n, "Today, %s", clock); else if (days == 1) snprintf(out, n, "Yesterday, %s", clock); else { char day[24]; strftime(day, sizeof(day), a.tm_year == b.tm_year ? "%d %b" : "%d %b %Y", &a); snprintf(out, n, a.tm_year == b.tm_year ? "%s, %s" : "%s", day + (day[0] == '0'), clock); }
}
int file_order(const char* a, const char* b) {
    const char *p = a, *q = b;
    while (*p && *q) {
        if (isdigit((unsigned char)*p) && isdigit((unsigned char)*q)) { while (*p == '0') p++; while (*q == '0') q++; int n = 0, m = 0; while (isdigit((unsigned char)p[n])) n++; while (isdigit((unsigned char)q[m])) m++; if (n != m) return n - m; int c = strncmp(p, q, (size_t)n); if (c) return c; p += n; q += m; continue; }
        int c = tolower((unsigned char)*p) - tolower((unsigned char)*q); if (c) return c; p++; q++;
    }
    return *p ? 1 : *q ? -1 : strcmp(a, b);
}
const char* file_home(void) { const char* h = getenv("HOME"); return h && h[0] == '/' && strlen(h) < 200 ? h : "/home/nexus"; }
static const struct { const char *name, *key; int glyph; } USER[] = {{"Desktop", "DESKTOP", G_DISPLAY}, {"Documents", "DOCUMENTS", G_TEXT}, {"Downloads", "DOWNLOAD", G_DOWNLOAD}, {"Pictures", "PICTURES", G_IMAGE}, {"Music", "MUSIC", G_MUSIC}, {"Videos", "VIDEOS", G_VIDEO}};
#define USERS_N ((int)(sizeof(USER) / sizeof(*USER)))
void file_user_folders(void) {
    char path[PATH_MAX]; const char* home = file_home(); struct stat st; if (stat(home, &st) || st.st_uid != getuid()) return;
    snprintf(path, sizeof(path), "%s/.config", home); mkdir(path, 0700); snprintf(path, sizeof(path), "%s/.config/user-dirs.dirs", home); int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644); if (fd < 0) return;
    for (int i = 0; i < USERS_N; i++) { char line[128]; int n = snprintf(line, sizeof(line), "XDG_%s_DIR=\"$HOME/%s\"\n", USER[i].key, USER[i].name); if (write(fd, line, (size_t)n)) {} snprintf(path, sizeof(path), "%s/%s", home, USER[i].name); mkdir(path, 0755); }
    close(fd); snprintf(path, sizeof(path), "%s/.hidden", home); fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);     /* names that file managers do not list */
    if (fd >= 0) { static const char names[] = "chrome-desktop-profile\nchrome-installed-profile\nchrome-user-profile\nfirefox-profile\nLegacy\n"; if (write(fd, names, sizeof(names) - 1)) {} close(fd); }
}
/* indices: 0 home, 1.. the user's folders, 10 computer, 11 the Windows drive, 12 trash, 20+i drives */
bool file_side_path(int index, char* out, size_t n) {
    if (index == 0) snprintf(out, n, "%s", file_home()); else if (index >= 1 && index <= USERS_N) snprintf(out, n, "%s/%s", file_home(), USER[index - 1].name); else if (index == 10) snprintf(out, n, "/"); else if (index == 11) snprintf(out, n, "%s/.wine/drive_c", file_home());
    else if (index == 12) trash_folder(out, n, "files"); else if (index >= 20 && places_drive(index - 20)) snprintf(out, n, "%s", places_drive(index - 20)->point); else return false;
    return true;
}
static int side_row(int first, int index, int x, int y, int w, int glyph, uint32_t tint, const char* label, const char* current, bool nested, int drop) {
    char path[PATH_MAX]; file_side_path(index, path, sizeof(path)); size_t n = strlen(path); bool here = current && (!strcmp(current, path) || (nested && !strncmp(current, path, n) && current[n] == '/'));
    ui_side_item(first + index, x + 8, y, w - 16, glyph, tint, label, NULL, here); if (drop == first + index) ui_stroke_color(x + 8, y, w - 16, 32, 8, ui_accent, 255); return y + 33;
}
void file_side_draw(int first, int x, int y, int w, int bottom, const char* current, bool trash, int drop) {
    char path[PATH_MAX]; struct stat st; y = side_row(first, 0, x, y, w, G_HOME, 0, "Home", current, false, drop);
    for (int i = 0; i < USERS_N && y + 33 < bottom; i++) { file_side_path(i + 1, path, sizeof(path)); if (stat(path, &st) || !S_ISDIR(st.st_mode)) continue; y = side_row(first, i + 1, x, y, w, USER[i].glyph, 0, USER[i].name, current, true, drop); }
    y += 8; if (y + 60 > bottom) return; ui_side_head(x + 18, y, "LOCATIONS"); y += 26; y = side_row(first, 10, x, y, w, G_DISPLAY, 0xA3A6AE, "Computer", current, false, drop);
    file_side_path(11, path, sizeof(path)); if (!access(path, F_OK) && y + 33 < bottom) y = side_row(first, 11, x, y, w, G_WINDOWS, 0xA3A6AE, "Windows (C:)", current, true, drop);
    for (int i = 0; i < places_count() && i < 8 && y + 33 < bottom; i++) { int top = y; y = side_row(first, 20 + i, x, y, w - 30, G_DISK, 0xA3A6AE, places_drive(i)->name, current, true, drop); ui_icon_button(first + FILE_SIDE_EJECT + i, x + w - 36, top + 2, 28, G_EJECT, 0, "Eject");
        static char reported[8][160]; char line[160]; snprintf(line, sizeof(line), "[64] AURORA FILES DRIVE x=%d y=%d eject=%d,%d name=%s\n", x + 60, top + 16, x + w - 22, top + 16, places_drive(i)->name); if (strcmp(line, reported[i])) { strcpy(reported[i], line); fputs(line, stdout); fflush(stdout); } }   /* for tests, which cannot see it */
    if (trash && y + 33 < bottom) side_row(first, 12, x, y, w, G_TRASH, 0xA3A6AE, "Trash", current, true, drop);
}
