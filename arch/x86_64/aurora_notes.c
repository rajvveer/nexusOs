/* Notes. Without an argument it is a notebook: the notes are text files in ~/Documents/Notes (and the old ~/notes.txt),
 * listed at the left, saved by themselves and named after their first line. With a file it is an editor for that one
 * file, which is written only on Save. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_area.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_textfile.h"
#include "aurora_trash.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

enum { NOTE = 1, SEARCH, SEARCH_CLEAR, NEW, BODY, BAR, LIST_BAR, UNDO, FIND, FIND_TEXT, FIND_STEP, FIND_CLOSE, SWAP_TEXT, SWAP, MORE, SAVE, LIST, SIDE_SHOW };
enum { M_NEW = 1, M_DUPLICATE, M_DELETE, M_SHOW, M_FIND, M_SWAP, M_MONO, M_LARGER, M_SMALLER, M_SIZE, M_SAVE_AS, M_CUT, M_COPY, M_PASTE, M_ALL, M_RELOAD, M_SIDE };
enum focus { EDITOR, SEARCHING, FINDING, SWAPPING };
#define SIDE_W 264
#define ROW_H 62
struct entry { char* path; char title[100], preview[120]; int64_t when; bool shown; };
static struct entry* notes; static int note_count, current = -1; static bool notebook, sidebar = true, failed, renames; static char dir[PATH_MAX];
static struct text_file file; static struct text_area area; static unsigned saved, counted = (unsigned)-1; static uint64_t changed_at; static unsigned seen;
static enum focus focus; static struct ui_edit search, find, swap; static bool finding, swapping; static struct ui_scroll list_scroll; static int win_w, win_h, side_w, list_y, list_h; static long words, letters; static int match_count, match_at; static bool matches_old = true;
static struct timespec dir_time; static uint64_t polled;

static bool dirty(void) { return area.version != saved; }
static const char* leaf_of(const char* path) { const char* s = strrchr(path, '/'); return s ? s + 1 : path; }
static void home_file(char* out, size_t n) { snprintf(out, n, "%s/notes.txt", file_home()); }
static void config_path(char* out, size_t n) { snprintf(out, n, "%s/.config/aurora", file_home()); mkdir(out, 0700); strncat(out, "/notes.conf", n - strlen(out) - 1); }
static void config_load(void) { char path[PATH_MAX], line[64]; config_path(path, sizeof(path)); FILE* f = fopen(path, "re"); int v; if (!f) return; while (fgets(line, sizeof(line), f)) { if (sscanf(line, "size=%d", &v) == 1 && v >= 11 && v <= 32) area.px = v; if (sscanf(line, "mono=%d", &v) == 1) area.mono = v; if (sscanf(line, "sidebar=%d", &v) == 1) sidebar = v; } fclose(f); }
static void config_save(void) { char path[PATH_MAX]; config_path(path, sizeof(path)); FILE* f = fopen(path, "we"); if (!f) return; fprintf(f, "size=%d\nmono=%d\nsidebar=%d\n", area.px, area.mono, sidebar); fclose(f); }

/* ---- the notes ---- */
static void summary(const char* s, size_t n, char* title, size_t tn, char* preview, size_t pn) {     /* first line, then the words after it */
    size_t i = 0, k = 0; while (i < n && (s[i] == '\n' || s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '#')) i++;
    while (i < n && s[i] != '\n' && s[i] != '\r' && k < tn - 1) title[k++] = s[i++]; while (k && ((unsigned char)title[k - 1] & 0xC0) == 0x80 && i < n && ((unsigned char)s[i] & 0xC0) == 0x80) k--; if (k && k == tn - 1 && (unsigned char)title[k - 1] >= 0xC0) k--; while (k && title[k - 1] == ' ') k--; title[k] = 0;
    while (i < n && s[i] != '\n') i++; bool space = false; k = 0; for (; i < n && k < pn - 5; i++) { unsigned char c = (unsigned char)s[i]; if (c <= 32) { space = k > 0; continue; } if (space) { preview[k++] = ' '; space = false; } preview[k++] = (char)c; } while (k && i < n && ((unsigned char)s[i] & 0xC0) == 0x80) { bool lead = ((unsigned char)preview[k - 1] & 0xC0) == 0xC0; k--; if (lead) break; } preview[k] = 0;
}
static bool contains(const char* s, size_t n, const char* needle) { size_t m = strlen(needle); if (!m) return true; for (size_t i = 0; i + m <= n; i++) if (!strncasecmp(s + i, needle, m)) return true; return false; }
static void filter(void) {      /* the search looks in the whole text */
    for (int i = 0; i < note_count; i++) {
        struct entry* e = &notes[i]; e->shown = true; if (!search.text[0]) continue; if (i == current) { e->shown = contains(area.text, area.len, search.text); continue; }
        struct text_file f; size_t n; char* s = text_file_load(&f, e->path, &n); e->shown = s && contains(s, n, search.text); free(s);
    }
}
static int newer(const void* a, const void* b) { const struct entry *x = a, *y = b; return x->when < y->when ? 1 : x->when > y->when ? -1 : strcmp(x->path, y->path); }
static bool note_name(const char* name) { const char* dot = strrchr(name, '.'); return name[0] != '.' && dot && (!strcasecmp(dot, ".txt") || !strcasecmp(dot, ".md")); }
static void add_note(const char* path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK); if (fd < 0) return; struct stat st; if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return; }
    char head[1024]; ssize_t n = read(fd, head, sizeof(head)); close(fd); if (n < 0 || memchr(head, 0, (size_t)n)) return; struct entry* p = realloc(notes, (size_t)(note_count + 1) * sizeof(*p)); if (!p) return; notes = p; p += note_count; memset(p, 0, sizeof(*p)); if (!(p->path = strdup(path))) return;
    summary(head, (size_t)n, p->title, sizeof(p->title), p->preview, sizeof(p->preview)); p->when = st.st_mtime; p->shown = true; note_count++;
}
static void scan(void) {
    char keep[PATH_MAX], path[PATH_MAX]; snprintf(keep, sizeof(keep), "%s", file.path); for (int i = 0; i < note_count; i++) free(notes[i].path); note_count = 0; current = -1; struct stat st; if (!stat(dir, &st)) dir_time = st.st_mtim;
    home_file(path, sizeof(path)); add_note(path); DIR* d = opendir(dir); struct dirent* e; while (d && (e = readdir(d))) if (note_name(e->d_name)) { snprintf(path, sizeof(path), "%s/%s", dir, e->d_name); add_note(path); } if (d) closedir(d);
    if (note_count) qsort(notes, (size_t)note_count, sizeof(*notes), newer); for (int i = 0; i < note_count; i++) if (!strcmp(notes[i].path, keep)) current = i; filter();
}
static void stem_of(const char* title, char* out, size_t n) {   /* a file name from the title */
    size_t k = 0; for (const char* p = title; *p && k < n - 1 && k < 60; p++) { unsigned char c = (unsigned char)*p; if (c < 32 || strchr("/\\:*?\"<>|", c)) c = ' '; if ((c == ' ' || c == '.') && !k) continue; if (c == ' ' && k && out[k - 1] == ' ') continue; out[k++] = (char)c; } while (k && ((unsigned char)title[k] & 0xC0) == 0x80 && ((unsigned char)out[k - 1] & 0x80)) { bool lead = ((unsigned char)out[k - 1] & 0xC0) == 0xC0; k--; if (lead) break; } while (k && (out[k - 1] == ' ' || out[k - 1] == '.')) k--; out[k] = 0; if (!k) snprintf(out, n, "New note");
}
static bool free_name(const char* stem, char* out, size_t n) { for (int i = 1; i < 1000; i++) { struct stat st; if (i == 1) snprintf(out, n, "%s/%s.txt", dir, stem); else snprintf(out, n, "%s/%s %d.txt", dir, stem, i); if (lstat(out, &st)) return errno == ENOENT; } return false; }
static bool named_after(const char* path, const char* stem) { const char* leaf = leaf_of(path); size_t n = strlen(stem); if (strncmp(leaf, stem, n)) return false; leaf += n; if (*leaf == ' ') { leaf++; while (*leaf >= '0' && *leaf <= '9') leaf++; } return !strcmp(leaf, ".txt") || !strcmp(leaf, ".md"); }
static void count(void) {
    if (counted == area.version) return; counted = area.version; words = letters = 0; bool in = false; for (size_t i = 0; i < area.len; i++) { unsigned char c = (unsigned char)area.text[i]; if ((c & 0xC0) != 0x80 && c != '\n') letters++; bool letter = c > 32; if (letter && !in) words++; in = letter; }
}
static void title_window(void) { static char last[180]; char t[180]; if (notebook) strcpy(t, "Notes"); else snprintf(t, sizeof(t), "%s%.150s", dirty() ? "* " : "", leaf_of(file.path)); if (strcmp(t, last)) app_title(strcpy(last, t)); }
static void mark_saved(void) { saved = seen = area.version; area.typed = 0; title_window(); }
static bool save(void) {
    if (failed) return false; char title[100], preview[120], stem[80], to[PATH_MAX]; summary(area.text, area.len, title, sizeof(title), preview, sizeof(preview));
    if (notebook && !file.path[0]) { stem_of(title, stem, sizeof(stem)); if (!free_name(stem, file.path, sizeof(file.path))) { ui_toastf("Notes cannot be saved in %s", dir); return false; } renames = true; }
    if (!text_file_save(&file, area.text, area.len)) {
        int e = errno; changed_at = app_ms() + 5000; if (e == EBUSY) ui_toast(notebook ? "This note was changed by another program" : "The file was changed by another program. Reload it, or use Save as."); else ui_toastf("Save: %s", strerror(e)); printf("[64] AURORA NOTES SAVE FAILED error=%d path=%s\n", e, file.path); fflush(stdout); return false;
    }
    printf("[64] AURORA NOTES SAVED bytes=%zu path=%s\n", area.len, file.path); fflush(stdout); mark_saved();
    if (notebook && renames) { stem_of(title, stem, sizeof(stem)); if (title[0] && !named_after(file.path, stem) && free_name(stem, to, sizeof(to)) && !rename(file.path, to)) { if (current >= 0) { char* p = strdup(to); if (p) { free(notes[current].path); notes[current].path = p; } } snprintf(file.path, sizeof(file.path), "%s", to); } }
    if (notebook) scan(); return true;
}
static bool open_path(const char* path) {
    size_t n; char* s = text_file_load(&file, path, &n); failed = !s; if (!s) { int e = errno; snprintf(file.path, sizeof(file.path), "%s", path); area_set(&area, "", 0); area.read_only = true; mark_saved(); ui_toastf("%s: %s", leaf_of(path), e == EILSEQ ? "this is no text file" : e == EFBIG ? "larger than 64 MB" : strerror(e)); return false; }
    area.read_only = false; area_set(&area, s, n); free(s); mark_saved(); matches_old = true; char title[100], preview[120], stem[80], home[PATH_MAX]; summary(area.text, area.len, title, sizeof(title), preview, sizeof(preview)); stem_of(title, stem, sizeof(stem)); home_file(home, sizeof(home)); renames = notebook && strcmp(path, home) && named_after(path, stem); return true;
}
static bool settle(void) {      /* before another note is shown: keep this one; an empty one goes */
    if (!notebook || failed) return true; if (dirty() && (area.len || file.existed)) { if (!save()) return false; }
    if (file.existed && !area.len && file.path[0] && !strncmp(file.path, dir, strlen(dir))) { unlink(file.path); scan(); } return true;
}
static void show_note(int i) { if (i < 0 || i >= note_count) return; char path[PATH_MAX]; snprintf(path, sizeof(path), "%s", notes[i].path); if (!strcmp(path, file.path)) { focus = EDITOR; return; } if (!settle()) return; open_path(path); current = -1; for (int k = 0; k < note_count; k++) if (!strcmp(notes[k].path, path)) current = k; ui_scroll_show(&list_scroll, 0, 0); focus = EDITOR; finding = swapping = false; }
static void new_note(void) { if (!notebook) { app_start_aurora("notes", NULL); return; } if (!settle()) return; memset(&file, 0, sizeof(file)); failed = false; area.read_only = false; area_set(&area, "", 0); mark_saved(); current = -1; focus = EDITOR; finding = false; search.text[0] = 0; search.cursor = search.anchor = 0; filter(); }
static void remove_note(bool yes) {
    if (!yes) return; if (file.existed) { char stored[NAME_MAX + 1]; trash_make(); if (trash_put(file.path, stored)) { ui_toastf("Delete: %s", strerror(errno)); return; } trash_sync("files"); ui_toast("Moved to the Trash"); }
    int next = current; memset(&file, 0, sizeof(file)); area_set(&area, "", 0); mark_saved(); scan(); if (note_count) { if (next >= note_count) next = note_count - 1; if (next < 0) next = 0; char path[PATH_MAX]; snprintf(path, sizeof(path), "%s", notes[next].path); open_path(path); current = next; }
}

/* ---- finding ---- */
static void recount(void) { matches_old = false; match_count = area_matches(&area, find.text, &match_at); }
static void find_open(bool with_swap) { if (area.cursor != area.anchor) { size_t a = area.cursor < area.anchor ? area.cursor : area.anchor, b = area.cursor + area.anchor - a; if (b - a < 200 && !memchr(area.text + a, '\n', b - a)) { char s[256]; snprintf(s, sizeof(s), "%.*s", (int)(b - a), area.text + a); ui_edit_set(&find, s); } } finding = true; swapping = with_swap && !area.read_only; focus = FINDING; ui_edit_all(&find); recount(); }
static void find_step(int direction, bool here) { if (!find.text[0]) return; if (!area_find(&area, find.text, direction, here)) ui_toastf("\"%.60s\" is not in this text", find.text); recount(); }
static void swap_one(void) { size_t a = area.cursor < area.anchor ? area.cursor : area.anchor, b = area.cursor + area.anchor - a; if (b > a && b - a == strlen(find.text) && !strncasecmp(area.text + a, find.text, b - a)) area_replace(&area, a, b, swap.text, strlen(swap.text), false); if (area.anchor == area.cursor) area_find(&area, find.text, 1, true); recount(); }
static void swap_all(void) {
    size_t n = strlen(find.text), m = strlen(swap.text), used = 0; int done = 0; if (!n) return; recount(); if (!match_count) return; char* out = malloc(area.len + (size_t)match_count * m + 1); if (!out) return;
    for (size_t i = 0; i < area.len;) if (i + n <= area.len && !strncasecmp(area.text + i, find.text, n)) { memcpy(out + used, swap.text, m); used += m; i += n; done++; } else out[used++] = area.text[i++]; area_replace(&area, 0, area.len, out, used, false); area.cursor = area.anchor = 0; area_reveal(&area); free(out); recount(); ui_toastf(done == 1 ? "%d replacement" : "%d replacements", done);
}

/* ---- drawing ---- */
static void when_text(char* out, size_t n, int64_t t) { time_t now = time(NULL), then = (time_t)t; struct tm a, b; localtime_r(&now, &a); localtime_r(&then, &b); if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) strftime(out, n, "%H:%M", &b); else if (now - then < 6 * 86400 && now > then) strftime(out, n, "%a", &b); else strftime(out, n, a.tm_year == b.tm_year ? "%d %b" : "%d %b %Y", &b); }
static void draw_side(int w, int h) {
    ui_fill(0, 0, w, h, UI_SIDE); ui_vhair(w - 1, 0, h); ui_icon_button(UI_ID(NEW, 0), w - 42, 10, 32, G_PENCIL, 0, "New note (Ctrl+N)"); ui_entry(UI_ID(SEARCH, 0), 12, UI_HEADER + 4, w - 24, 30, &search, focus == SEARCHING, "Search notes", G_SEARCH, 0); if (search.text[0]) ui_icon_button(UI_ID(SEARCH_CLEAR, 0), w - 40, UI_HEADER + 7, 24, G_CLOSE, 0, "Clear");
    int shown = 0; for (int i = 0; i < note_count; i++) shown += notes[i].shown; bool fresh = notebook && !file.existed && !search.text[0]; if (fresh) shown++; list_y = UI_HEADER + 44; list_h = h - list_y - 4; ui_scroll_range(&list_scroll, list_h, shown * ROW_H + 8); ui_clip(0, list_y, w - 1, list_h); ui_hot(UI_ID(LIST, 0), 0, list_y, w - 1, list_h); int y = list_y + 2 - (int)list_scroll.pos;
    for (int i = fresh ? -1 : 0; i < note_count; i++) {
        struct entry self = {.when = time(NULL)}; const struct entry* e = i < 0 ? &self : &notes[i]; if (i >= 0 && !e->shown) continue; if (i < 0 || i == current) { int64_t when = e->when; self.when = when; summary(area.text, area.len > 2000 ? 2000 : area.len, self.title, sizeof(self.title), self.preview, sizeof(self.preview)); e = &self; }
        if (y > list_y + list_h) break; if (y + ROW_H > list_y) {
            int id = UI_ID(NOTE, i < 0 ? 0xFFFF : i); bool on = i < 0 || i == current; ui_row(id, 8, y, w - 17, ROW_H - 3, on); bool lit = on && app_focused(); char when[32]; when_text(when, sizeof(when), e->when); int tw = ui_txt_w(when, 12, 0); ui_txt_fit(20, y + 19, w - 50 - tw, e->title[0] ? e->title : "New note", 14, 1, lit ? 0xFFFFFF : UI_TEXT); ui_txt(w - 20 - tw, y + 19, when, 12, 0, lit ? 0xD8E6FF : UI_FAINT);
            ui_txt_fit(20, y + 40, w - 42, e->preview[0] ? e->preview : "No more text", 13, 0, lit ? 0xD8E6FF : e->preview[0] ? UI_SUB : UI_FAINT); }
        y += ROW_H;
    }
    ui_unclip(); ui_scrollbar(UI_ID(LIST_BAR, 0), w - 10, list_y, list_h, &list_scroll); if (!shown) ui_txt_c(w / 2, list_y + 50, search.text[0] ? "No note contains this" : "No notes yet", 13, 0, UI_FAINT);
}
static int find_height(void) { return finding ? swapping ? 82 : 44 : 0; }
static void draw_find(int x, int y, int w) {
    int h = find_height(); ui_fill(x, y, w, h, 0x202126); ui_hair(x, y + h - 1, w); char text[64]; int field = w - 24 - 190; if (field > 420) field = 420; if (field < 120) field = 120; if (matches_old) recount();
    ui_entry(UI_ID(FIND_TEXT, 0), x + 12, y + 7, field, 30, &find, focus == FINDING, "Find", G_SEARCH, 0); int at = x + 12 + field + 8; if (find.text[0]) { if (match_count && match_at) snprintf(text, sizeof(text), "%d of %d", match_at, match_count); else if (match_count) snprintf(text, sizeof(text), "%d found", match_count); else strcpy(text, "None"); } else text[0] = 0;
    ui_icon_button(UI_ID(FIND_STEP, 0), at, y + 7, 30, G_UP, match_count ? 0 : UI_OFF, "Previous (Shift+Enter)"); ui_icon_button(UI_ID(FIND_STEP, 1), at + 32, y + 7, 30, G_DOWN, match_count ? 0 : UI_OFF, "Next (Enter)"); ui_txt_fit(at + 70, y + 22, x + w - 46 - at - 70, text, 13, 0, match_count ? UI_SUB : UI_ORANGE); ui_icon_button(UI_ID(FIND_CLOSE, 0), x + w - 42, y + 7, 30, G_CLOSE, 0, "Close (Esc)");
    if (swapping) { ui_entry(UI_ID(SWAP_TEXT, 0), x + 12, y + 44, field, 30, &swap, focus == SWAPPING, "Replace with", G_PENCIL, 0); ui_button(UI_ID(SWAP, 0), at, y + 44, 78, 30, "Replace", 0, match_count ? 0 : UI_OFF); ui_button(UI_ID(SWAP, 1), at + 84, y + 44, 44, 30, "All", 0, match_count ? 0 : UI_OFF); }
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h; char text[PATH_MAX + 40]; side_w = notebook && sidebar && w >= 600 ? SIDE_W : 0; if (side_w) draw_side(side_w, h); title_window();
    int x = side_w ? side_w : UI_LIGHTS, right = w - 10, status = 28, aw = w - side_w; ui_icon_button(UI_ID(MORE, 0), right - 32, 10, 32, G_MORE, 0, "More"); right -= 38; if (!notebook) { bool on = dirty() || !file.existed; ui_button(UI_ID(SAVE, 0), right - 72, 11, 72, 30, "Save", 0, failed ? UI_OFF : on ? UI_PRIMARY : UI_OFF); right -= 80; }
    ui_icon_button(UI_ID(FIND, 0), right - 32, 10, 32, G_SEARCH, finding ? UI_ON : 0, "Find in this text (Ctrl+F)"); right -= 38; ui_icon_button(UI_ID(UNDO, 1), right - 32, 10, 32, G_REDO, area.undo_at < area.undo_n ? 0 : UI_OFF, "Redo (Ctrl+Shift+Z)"); ui_icon_button(UI_ID(UNDO, 0), right - 65, 10, 32, G_UNDO, area.undo_at ? 0 : UI_OFF, "Undo (Ctrl+Z)"); right -= 71;
    if (notebook) { x += 8; ui_icon_button(UI_ID(SIDE_SHOW, 0), x, 10, 32, G_SIDEBAR, 0, "Show or hide the list"); x += 38; if (!side_w) { ui_icon_button(UI_ID(NEW, 1), x, 10, 32, G_PENCIL, 0, "New note (Ctrl+N)"); x += 38; } if (file.existed && right - x > 120) { char when[64]; file_date_text(when, sizeof(when), file.seen.st_mtime); snprintf(text, sizeof(text), "%s%s", dirty() ? "Saving... " : "Edited ", dirty() ? "" : when); ui_txt_fit(x + 6, 26, right - x - 14, text, 13, 0, UI_FAINT); } }
    else { x += 6; file_icon(file_kind(leaf_of(file.path), 0100644), leaf_of(file.path), x, 15, 22); int end = ui_txt_fit(x + 32, 19, right - x - 60, leaf_of(file.path), 14, 1, UI_TEXT); if (dirty()) ui_dot(end + 9, 19, 3, ui_accent); snprintf(text, sizeof(text), "%.*s", (int)(leaf_of(file.path) - file.path > 1 ? leaf_of(file.path) - file.path - 1 : 1), file.path); ui_txt_fit(x + 32, 37, right - x - 44, text, 12, 0, UI_FAINT); }
    ui_hair(side_w, UI_HEADER - 1, aw); int y = UI_HEADER; if (finding) { draw_find(side_w, y, aw); y += find_height(); } int bottom = h - status;
    int pad = 24, room = aw - pad * 2, wide = notebook && !area.mono ? 760 : 0, tx = side_w + pad; if (wide && room > wide) { tx += (room - wide) / 2; room = wide; } area.title_px = notebook && !area.mono ? area.px * 165 / 100 : 0; int top = y + (notebook ? 14 : 8);
    ui_clip(side_w, top, aw, bottom - top); area_draw(&area, UI_ID(BODY, 0), tx, top, room, bottom - top, focus == EDITOR && !failed, 0xDFE1E6); if (!area.len && !failed) ui_txt(tx + 2, top + (area.title_px ? area.title_px : area.px) * 155 / 200, notebook ? "Title" : "Empty file", area.title_px ? area.title_px : area.px, notebook, 0x565962); ui_unclip(); ui_scrollbar(UI_ID(BAR, 0), w - 11, top, bottom - top, &area.scroll);
    if (failed) ui_empty(side_w + aw / 2, (y + bottom) / 2, G_WARN, "This file cannot be shown", "Notes opens plain text up to 64 MB.");
    count(); size_t line, column; area_place(&area, &line, &column); size_t picked = area.cursor > area.anchor ? area.cursor - area.anchor : area.anchor - area.cursor; ui_hair(side_w, bottom, aw); int cy = bottom + status / 2; snprintf(text, sizeof(text), "%ld %s, %ld characters", words, words == 1 ? "word" : "words", letters); ui_txt(side_w + 14, cy, text, 12, 0, UI_FAINT); if (picked) snprintf(text, sizeof(text), "%zu selected   Line %zu, column %zu", picked, line, column); else snprintf(text, sizeof(text), "Line %zu, column %zu", line, column); if (aw > 380) ui_txt_r(w - 14, cy, text, 12, 0, UI_FAINT);
}

/* ---- actions ---- */
static void save_as(const char* text) { if (!text || !*text) return; char to[PATH_MAX]; if (text[0] == '/') snprintf(to, sizeof(to), "%s", text); else if (text[0] == '~') snprintf(to, sizeof(to), "%s%s", file_home(), text + 1); else { const char* leaf = leaf_of(file.path); snprintf(to, sizeof(to), "%.*s%s", (int)(leaf - file.path), file.path, text); } struct text_file old = file; struct stat st; if (!lstat(to, &st)) { ui_toast("There is already a file with this name"); return; } memset(&file, 0, sizeof(file)); snprintf(file.path, sizeof(file.path), "%s", to); failed = false; if (!save()) file = old; }
static void reload(bool yes) { if (yes) { char path[PATH_MAX]; snprintf(path, sizeof(path), "%s", file.path); open_path(path); } }
static void size(int px) { if (px < 11 || px > 32) return; area.px = px; config_save(); }
static void menu_pick(int id) {
    switch (id) {
    case M_NEW: new_note(); break; case M_DUPLICATE: { char* s = malloc(area.len + 16); if (!s) break; size_t n = area.len; memcpy(s, area.text, n); if (settle()) { memset(&file, 0, sizeof(file)); area_set(&area, "", 0); area_replace(&area, 0, 0, s, n, false); area.cursor = area.anchor = 0; save(); ui_toast("Copied into a new note"); } free(s); break; }
    case M_DELETE: { char title[100], preview[120], text[180]; summary(area.text, area.len, title, sizeof(title), preview, sizeof(preview)); snprintf(text, sizeof(text), "\"%.100s\" goes to the Trash.", title[0] ? title : "New note"); ui_ask("Delete this note?", text, "Delete", UI_DANGER, remove_note); break; } case M_SHOW: if (file.existed && !app_start_aurora("files", file.path)) ui_toastf("Files: %s", strerror(errno)); break;
    case M_FIND: find_open(false); break; case M_SWAP: find_open(true); break; case M_MONO: area.mono = !area.mono; config_save(); break; case M_LARGER: size(area.px + 1); break; case M_SMALLER: size(area.px - 1); break; case M_SIZE: size(15); break; case M_SAVE_AS: ui_ask_text("Save as", "A name in the same folder, or a full path.", leaf_of(file.path), "Save", -1, save_as); break;
    case M_CUT: area_cut(&area); break; case M_COPY: area_copy(&area); break; case M_PASTE: area_paste(&area); break; case M_ALL: area.anchor = 0; area.cursor = area.len; break; case M_RELOAD: if (dirty()) ui_ask("Read the file again?", "Your changes since the last save are lost.", "Reload", UI_DANGER, reload); else reload(true); break; case M_SIDE: sidebar = !sidebar; config_save(); break;
    }
    app_redraw();
}
static void more_menu(void) {
    struct ui_item m[16]; int n = 0; if (notebook) { m[n++] = (struct ui_item){M_NEW, "New note", G_PENCIL, 0, "Ctrl+N"}; m[n++] = (struct ui_item){M_DUPLICATE, "Duplicate", G_COPY, area.len ? 0 : UI_OFF, NULL}; } else { m[n++] = (struct ui_item){M_SAVE_AS, "Save as...", G_SAVE, 0, "Ctrl+Shift+S"}; m[n++] = (struct ui_item){M_RELOAD, "Reload from disk", G_REFRESH, file.existed ? 0 : UI_OFF, NULL}; }
    m[n++] = (struct ui_item){M_SHOW, "Show in Files", G_FOLDER, file.existed ? 0 : UI_OFF, NULL}; m[n++] = (struct ui_item){0, NULL, 0, 0, NULL}; m[n++] = (struct ui_item){M_SWAP, "Find and replace...", G_SEARCH, failed ? UI_OFF : 0, "Ctrl+H"}; m[n++] = (struct ui_item){M_MONO, "Monospace text", G_TYPE, area.mono ? UI_ON : 0, NULL}; m[n++] = (struct ui_item){M_LARGER, "Larger text", G_ZOOM_IN, 0, "Ctrl++"}; m[n++] = (struct ui_item){M_SMALLER, "Smaller text", G_ZOOM_OUT, 0, "Ctrl+-"};
    if (notebook) { m[n++] = (struct ui_item){0, NULL, 0, 0, NULL}; m[n++] = (struct ui_item){M_DELETE, "Delete note", G_TRASH, UI_DANGER, NULL}; } ui_menu(win_w - 40, UI_HEADER - 6, m, n, menu_pick);
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit);
    switch (UI_KIND(hit)) {
    case NOTE: if (i != 0xFFFF) show_note(i); break; case SEARCH: focus = SEARCHING; ui_edit_click(&search, hit, x); break; case SEARCH_CLEAR: ui_edit_set(&search, ""); filter(); break; case NEW: new_note(); break; case UNDO: area_undo(&area, i); focus = EDITOR; break; case FIND: if (finding) { finding = swapping = false; focus = EDITOR; } else find_open(false); break;
    case FIND_TEXT: focus = FINDING; ui_edit_click(&find, hit, x); break; case SWAP_TEXT: focus = SWAPPING; ui_edit_click(&swap, hit, x); break; case FIND_STEP: find_step(i ? 1 : -1, false); break; case FIND_CLOSE: finding = swapping = false; focus = EDITOR; break; case SWAP: if (i) swap_all(); else swap_one(); break;
    case MORE: more_menu(); break; case SAVE: save(); break; case SIDE_SHOW: menu_pick(M_SIDE); break; case BODY: focus = EDITOR; break;
    }
}
static void drag(int x, int y, int phase) {
    static int what; if (phase == 0) { int hit = ui_at(x, y); what = UI_KIND(hit); if (what == BODY && !failed) area_press(&area, x, y); } if (what == BAR) ui_scroll_drag(&area.scroll, y, area.y, area.h, phase); else if (what == LIST_BAR) ui_scroll_drag(&list_scroll, y, list_y, list_h, phase); else if (what == BODY && phase == 1 && !failed) area_drag(&area, x, y); if (phase == 2) { what = 0; matches_old = true; } app_redraw();
}
static void context(int x, int y) {
    int hit = ui_at(x, y); if (UI_KIND(hit) == NOTE) { if (UI_INDEX(hit) != 0xFFFF) show_note(UI_INDEX(hit)); static const struct ui_item m[] = {{M_NEW, "New note", G_PENCIL, 0, "Ctrl+N"}, {M_DUPLICATE, "Duplicate", G_COPY, 0, NULL}, {M_SHOW, "Show in Files", G_FOLDER, 0, NULL}, {0, NULL, 0, 0, NULL}, {M_DELETE, "Delete note", G_TRASH, UI_DANGER, NULL}}; ui_menu(x, y, m, 5, menu_pick); }
    else if (UI_KIND(hit) == BODY) { focus = EDITOR; bool some = area.cursor != area.anchor; if (!some) { area_press(&area, x, y); area.anchor = area.cursor; } struct ui_item m[] = {{M_CUT, "Cut", G_CUT, some && !area.read_only ? 0 : UI_OFF, "Ctrl+X"}, {M_COPY, "Copy", G_COPY, some ? 0 : UI_OFF, "Ctrl+C"}, {M_PASTE, "Paste", G_PASTE, area.read_only ? UI_OFF : 0, "Ctrl+V"}, {0, NULL, 0, 0, NULL}, {M_ALL, "Select all", G_CHECK, 0, "Ctrl+A"}, {M_FIND, "Find...", G_SEARCH, 0, "Ctrl+F"}}; ui_menu(x, y, m, 6, menu_pick); }
}
static void wheel(int x, int y, int dx, int dy) { (void)y; (void)dx; ui_scroll_by(x < side_w ? &list_scroll : &area.scroll, dy); }
static void walk(int by) { int i = current; do i += by; while (i >= 0 && i < note_count && !notes[i].shown); if (i >= 0 && i < note_count) { show_note(i); int row = 0; for (int k = 0; k < i; k++) row += notes[k].shown; ui_scroll_show(&list_scroll, row * ROW_H, (row + 1) * ROW_H + 6); } }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    bool ctrl = mods & APP_CTRL, shift = mods & APP_SHIFT; uint32_t low = sym >= XKB_KEY_A && sym <= XKB_KEY_Z ? sym + 32 : sym;
    if (ctrl) switch (low) {
        case XKB_KEY_s: if (shift && !notebook) menu_pick(M_SAVE_AS); else if (notebook || dirty() || !file.existed) save(); else ui_toast("Already saved"); return true; case XKB_KEY_n: new_note(); return true; case XKB_KEY_f: if (shift && side_w) { focus = SEARCHING; ui_edit_all(&search); } else find_open(false); return true; case XKB_KEY_h: find_open(true); return true;
        case XKB_KEY_plus: case XKB_KEY_equal: case XKB_KEY_KP_Add: size(area.px + 1); return true; case XKB_KEY_minus: case XKB_KEY_KP_Subtract: size(area.px - 1); return true; case XKB_KEY_0: size(15); return true; case XKB_KEY_Page_Up: walk(-1); return true; case XKB_KEY_Page_Down: walk(1); return true; }
    if (sym == XKB_KEY_F3) { find_step(shift ? -1 : 1, false); return true; }
    if (focus == SEARCHING) { if (sym == XKB_KEY_Escape) { ui_edit_set(&search, ""); filter(); focus = EDITOR; return true; } if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { for (int i = 0; i < note_count; i++) if (notes[i].shown) { show_note(i); break; } return true; } if (sym == XKB_KEY_Down || sym == XKB_KEY_Up) { walk(sym == XKB_KEY_Down ? 1 : -1); focus = SEARCHING; return true; } if (ui_edit_key(&search, sym, mods, utf8)) { filter(); return true; } return false; }
    if (focus == FINDING || focus == SWAPPING) {
        if (sym == XKB_KEY_Escape) { finding = swapping = false; focus = EDITOR; return true; } if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) { if (swapping) { focus = focus == FINDING ? SWAPPING : FINDING; ui_edit_all(focus == FINDING ? &find : &swap); } return true; } if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_Down || sym == XKB_KEY_Up) { if (focus == SWAPPING && (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter)) swap_one(); else find_step(shift || sym == XKB_KEY_Up ? -1 : 1, false); return true; }
        if (ctrl && (low == XKB_KEY_z || low == XKB_KEY_y)) { matches_old = true; return area_key(&area, sym, mods, utf8); }   /* a replacement is undone from here too */
        char before[sizeof(find.text)]; strcpy(before, find.text); if (ui_edit_key(focus == FINDING ? &find : &swap, sym, mods, utf8)) { if (strcmp(before, find.text)) { if (find.text[0]) area_find(&area, find.text, 1, true); recount(); } return true; } return false; }
    if (sym == XKB_KEY_Escape) { if (finding) finding = swapping = false; else area.anchor = area.cursor; return true; } if (failed) return false; matches_old = true; return area_key(&area, sym, mods, utf8);
}
static bool tick(void) {
    uint64_t now = app_ms(); bool changed = false; if (area.version != seen) { seen = area.version; changed_at = now; matches_old = true; changed = true; }
    if (notebook && !failed && dirty() && now > changed_at + 800 && !ui_overlay_open()) { if (area.len || file.existed) { save(); changed = true; } }
    if (notebook && now > polled + 1500 && !dirty()) { polled = now; struct stat st; if (!stat(dir, &st) && (st.st_mtim.tv_sec != dir_time.tv_sec || st.st_mtim.tv_nsec != dir_time.tv_nsec)) { scan(); changed = true; } if (file.existed && !text_file_same(&file)) { char path[PATH_MAX]; snprintf(path, sizeof(path), "%s", file.path); if (access(path, F_OK)) { memset(&file, 0, sizeof(file)); area_set(&area, "", 0); mark_saved(); scan(); if (note_count) show_note(0); } else { size_t at = area.cursor; open_path(path); area.cursor = area.anchor = at < area.len ? at : area.len; } changed = true; } }
    return changed;
}
static void leave(bool yes) { if (yes) app_quit(); }
static bool closing(void) { if (notebook) { if (settle()) return true; ui_ask("Close without saving?", "The last changes to this note could not be saved.", "Close", UI_DANGER, leave); return false; } if (!dirty() || failed) return true; ui_ask("Close without saving?", "Your changes to this file are lost.", "Discard", UI_DANGER, leave); return false; }
static void cleanup(void) { for (int i = 0; i < note_count; i++) free(notes[i].path); free(notes); notes = NULL; note_count = 0; area_free(&area); }
int notes_app_open(const char* path) {
    static const struct app_hooks hooks = {.key = key, .context = context, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 100, .close = closing, .cleanup = cleanup}; int id = window_create("Notes", 0, 0, 100, 38, draw, NULL); if (id < 0) return id; area.px = 15; config_load(); notebook = !path; app_size(notebook ? 980 : 860, 640, 360, 280); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click);
    if (!notebook) { open_path(path); const char* dot = strrchr(leaf_of(path), '.'); if (area.len > 512 * 1024 || file_kind(leaf_of(path), 0100644) == KIND_CODE || (dot && strcasestr(".log.conf.cfg.ini.csv.desktop.service.list.", dot))) area.mono = true; if (!file.existed && !failed) ui_toast("New file"); return id; }
    file_user_folders(); snprintf(dir, sizeof(dir), "%s/Documents/Notes", file_home()); if (mkdir(dir, 0755) && errno == ENOENT) { char up[PATH_MAX]; snprintf(up, sizeof(up), "%s/Documents", file_home()); mkdir(up, 0755); mkdir(dir, 0755); }
    scan(); char start[PATH_MAX]; if (note_count) { snprintf(start, sizeof(start), "%s", notes[0].path); open_path(start); current = 0; } else { home_file(start, sizeof(start)); open_path(start); } return id;
}
