/* Aurora dialogs for the desktop portal (xdg-desktop-portal-aurora): aurora-app filechooser | prompt.
 * Parameters come in the environment (the portal backend starts the dialog in the requesting user's session):
 *   AURORA_DIALOG_FD       descriptor the result is written to (required): chosen absolute paths, one per line, or
 *                          "allow"/"deny" (prompt)
 *   AURORA_DIALOG_TITLE    window title;  AURORA_DIALOG_BODY  the question (prompt);  AURORA_DIALOG_ACCEPT  button label
 *   AURORA_DIALOG_MODE     open | open-multiple | folder | save   (filechooser)
 *   AURORA_DIALOG_FOLDER   first folder (default $HOME);  AURORA_DIALOG_NAME  proposed file name (save)
 *   AURORA_DIALOG_PATTERNS glob patterns of files to list, ';'-separated (folders are always listed)
 * Keyboard: Up/Down select, Enter opens a folder or chooses, Backspace goes up (or edits the name when saving), Space
 * marks files (open-multiple; also Ctrl or Shift and a click), Tab moves between the name field and the list / between
 * the buttons, typing searches in the list, Esc cancels. A program can open these while the user types in another window:
 * no answer counts before the window has had the keyboard for a moment (app_calm).
 * Exit status 0 with a result, 1 cancelled, 2 bad parameters. Lines "[64] AURORA DIALOG ..." go to stdout for tests. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_dialogs.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_pictures.h"
#include "aurora_places.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

enum { OPEN, OPEN_MULTIPLE, FOLDER, SAVE };
enum { SIDE = 1, UP, CRUMB, SEARCH, ROW, BAR, NAME, CANCEL, ACCEPT, MAKE, BLANK };
enum { SIDE_W = 190, FOOT = 60, ROW_H = 34 };
static int mode, result_fd = -1;
static char folder[PATH_MAX], patterns[512], fault[256], body[1024], accept_label[64], title[128];
struct entry { char* name; int64_t size, when; bool dir, marked; uint8_t kind; };
static struct entry* entries; static size_t count, selected; static int list_x, list_y, list_w, list_h;
static struct ui_scroll scroll; static struct ui_edit name, search; static bool name_focus, search_focus, deny_focus = true;

static void finish(const char* text, int code) {
    if (text && result_fd >= 0) { size_t n = strlen(text); if (write(result_fd, text, n) != (ssize_t)n) code = 1; }
    if (result_fd >= 0) close(result_fd);
    printf("[64] AURORA DIALOG %s\n", code ? "CANCELLED" : "DONE"); fflush(stdout);
    exit(code);
}
static bool listed(const char* file) {
    if (!patterns[0]) return true;
    char copy[sizeof(patterns)]; snprintf(copy, sizeof(copy), "%s", patterns);
    for (char* save = NULL, *p = strtok_r(copy, ";", &save); p; p = strtok_r(NULL, ";", &save)) if (!fnmatch(p, file, FNM_CASEFOLD)) return true;
    return false;
}
static int by_kind_then_name(const void* a, const void* b) {
    const struct entry *x = a, *y = b; if (x->dir != y->dir) return x->dir ? -1 : 1; int c = file_order(x->name, y->name); return c ? c : strcmp(x->name, y->name);
}
static void load(void) {
    for (size_t i = 0; i < count; i++) free(entries[i].name);
    free(entries); entries = NULL; count = selected = 0; scroll.pos = scroll.target = 0; fault[0] = 0;
    DIR* d = opendir(folder); if (!d) { snprintf(fault, sizeof(fault), "%.180s: %s", folder, strerror(errno)); return; }
    struct dirent* e;
    while ((e = readdir(d)) && count < 20000) {
        if (e->d_name[0] == '.') continue;   /* hidden files are not offered */
        char full[PATH_MAX]; struct stat st;
        if ((size_t)snprintf(full, sizeof(full), "%s/%s", folder, e->d_name) >= sizeof(full) || stat(full, &st)) continue;
        bool dir = S_ISDIR(st.st_mode);
        if (!dir && (mode == FOLDER || !S_ISREG(st.st_mode) || !listed(e->d_name))) continue;
        if (search.text[0] && !strcasestr(e->d_name, search.text)) continue;
        struct entry* grown = realloc(entries, (count + 1) * sizeof(*entries)); if (!grown) break;
        entries = grown; entries[count] = (struct entry){strdup(e->d_name), st.st_size, st.st_mtime, dir, false, (uint8_t)file_kind(e->d_name, st.st_mode)};
        if (!entries[count].name) break;
        count++;
    }
    closedir(d); if (count > 1) qsort(entries, count, sizeof(*entries), by_kind_then_name);
    printf("[64] AURORA DIALOG FOLDER path=%s items=%zu\n", folder, count); fflush(stdout);
}
static void go(const char* path) { char real[PATH_MAX]; if (realpath(path, real)) { snprintf(folder, sizeof(folder), "%s", real); ui_edit_set(&search, ""); search_focus = false; load(); } }
static void up(void) { char next[PATH_MAX]; snprintf(next, sizeof(next), "%s", folder); char* slash = strrchr(next, '/'); if (slash && slash != next) *slash = 0; else strcpy(next, "/"); go(next); }
static void save_now(bool yes) { if (!yes) return; char full[PATH_MAX + 2]; int n = snprintf(full, sizeof(full), "%s%s%s\n", folder, folder[1] ? "/" : "", name.text); if (n > 0 && n < PATH_MAX) finish(full, 0); }
static void choose(void) {
    static char out[65536]; size_t used = 0; out[0] = 0;
#define ADD(path) do { int n_ = snprintf(out + used, sizeof(out) - used, "%s\n", path); if (n_ < 0 || (size_t)n_ >= sizeof(out) - used) finish(NULL, 1); used += (size_t)n_; } while (0)
    char full[PATH_MAX];
    if (mode == SAVE) {
        if (!name.text[0] || strchr(name.text, '/') || !strcmp(name.text, ".") || !strcmp(name.text, "..")) { snprintf(fault, sizeof(fault), "Type a file name."); name_focus = true; return; }
        if ((size_t)snprintf(full, sizeof(full), "%s/%s", folder, name.text) >= sizeof(full)) return;
        if (!access(full, F_OK)) { char text[400]; snprintf(text, sizeof(text), "\"%.200s\" is already in this folder. Saving replaces it.", name.text); ui_ask("Replace the file?", text, "Replace", UI_DANGER, save_now); return; }
        save_now(true); return;
    }
    if (mode == FOLDER) {
        if (count && selected < count && entries[selected].dir) snprintf(full, sizeof(full), "%s/%s", folder, entries[selected].name); else snprintf(full, sizeof(full), "%s", folder);
        ADD(full); finish(out, 0);
    }
    bool any = false;
    for (size_t i = 0; mode == OPEN_MULTIPLE && i < count; i++) if (entries[i].marked) { snprintf(full, sizeof(full), "%s/%s", folder, entries[i].name); ADD(full); any = true; }
    if (!any) {
        if (!count || selected >= count) return;
        snprintf(full, sizeof(full), "%s/%s", folder, entries[selected].name);
        if (entries[selected].dir) { go(full); return; }
        ADD(full);
    }
#undef ADD
    finish(out, 0);
}
static void pick(size_t i) { selected = i; name_focus = search_focus = false; if (i < count && mode == SAVE && !entries[i].dir) ui_edit_set(&name, entries[i].name); ui_scroll_show(&scroll, (int)i * ROW_H, (int)(i + 1) * ROW_H + 8); }
static void enter(void) { if (count && selected < count && entries[selected].dir && mode != FOLDER) { char next[PATH_MAX]; snprintf(next, sizeof(next), "%s/%s", folder, entries[selected].name); go(next); } else choose(); }
static void made(const char* text) {
    if (!text || !*text || strchr(text, '/')) return; char full[PATH_MAX]; if ((size_t)snprintf(full, sizeof(full), "%s/%s", folder, text) >= sizeof(full)) return;
    if (mkdir(full, 0755)) { ui_toastf("The folder could not be created: %s", strerror(errno)); return; } if (mode == FOLDER) { load(); for (size_t i = 0; i < count; i++) if (!strcmp(entries[i].name, text)) pick(i); } else go(full);
}
static bool chooser_key(uint32_t sym, unsigned mods, const char* utf8) {
    bool enter_key = sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter; if (enter_key && !app_calm(false)) return true;
    if (sym == XKB_KEY_Escape) { if (search_focus) { ui_edit_set(&search, ""); search_focus = false; load(); } else finish(NULL, 1); return true; }
    if (sym == XKB_KEY_Tab && mode == SAVE) { name_focus = !name_focus; search_focus = false; return true; }
    if (search_focus) { if (enter_key || sym == XKB_KEY_Down) { search_focus = false; if (enter_key && count) enter(); return true; } char before[1024]; strcpy(before, search.text); if (ui_edit_key(&search, sym, mods, utf8)) { if (strcmp(before, search.text)) load(); return true; } }
    if (name_focus) { if (enter_key) choose(); else { ui_edit_key(&name, sym, mods, utf8); fault[0] = 0; } return true; }
    if ((mods & APP_CTRL) && (sym == XKB_KEY_f || sym == XKB_KEY_F)) { search_focus = true; return true; }
    if ((mods & APP_CTRL) && (sym == XKB_KEY_a) && mode == OPEN_MULTIPLE) { for (size_t i = 0; i < count; i++) entries[i].marked = !entries[i].dir; return true; }
    if (sym == XKB_KEY_Up && selected) pick(selected - 1); else if (sym == XKB_KEY_Down && selected + 1 < count) pick(selected + 1); else if (sym == XKB_KEY_Page_Up) pick(selected > 8 ? selected - 8 : 0); else if (sym == XKB_KEY_Page_Down && count) pick(selected + 8 < count ? selected + 8 : count - 1);
    else if (sym == XKB_KEY_Home) pick(0); else if (sym == XKB_KEY_End && count) pick(count - 1); else if (sym == XKB_KEY_BackSpace) up(); else if (sym == XKB_KEY_space && mode == OPEN_MULTIPLE && selected < count && !entries[selected].dir) entries[selected].marked = !entries[selected].marked;
    else if (enter_key) enter(); else if ((unsigned char)utf8[0] > 32 && utf8[0] != 127) { search_focus = true; ui_edit_set(&search, utf8); load(); }
    return true;
}
static void crumb_path(int back, char* out) { snprintf(out, PATH_MAX, "%s", folder); while (back-- > 0) { char* s = strrchr(out, '/'); if (!s || s == out) { strcpy(out, "/"); return; } *s = 0; } }
static void chooser_click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit); char path[PATH_MAX];
    if (!app_calm(false) && (UI_KIND(hit) == ACCEPT || (UI_KIND(hit) == ROW && app_clicks() == 2))) return;
    switch (UI_KIND(hit)) {
    case SIDE: if (i >= FILE_SIDE_EJECT) { char at[PATH_MAX]; const struct place_drive* d = places_drive(i - FILE_SIDE_EJECT); snprintf(at, sizeof(at), "%s", d ? d->point : "-"); size_t n = strlen(at); if (!strncmp(folder, at, n) && (!folder[n] || folder[n] == '/')) go(file_home()); places_eject(i - FILE_SIDE_EJECT); } else if (file_side_path(i, path, sizeof(path))) go(path); break;
    case UP: up(); break; case CRUMB: crumb_path(i, path); go(path); break; case SEARCH: search_focus = true; name_focus = false; ui_edit_click(&search, hit, x); break;
    case NAME: name_focus = true; search_focus = false; ui_edit_click(&name, hit, x); break; case CANCEL: finish(NULL, 1); break; case ACCEPT: choose(); break; case MAKE: ui_ask_text("New folder", NULL, "New folder", "Create", -1, made); break;
    case ROW: if ((size_t)i >= count) break;
        if (app_clicks() == 2) { selected = (size_t)i; if (entries[i].dir) { snprintf(path, sizeof(path), "%s/%s", folder, entries[i].name); go(path); } else { pick((size_t)i); choose(); } break; }
        if (mode == OPEN_MULTIPLE && !entries[i].dir) { if (app_mods() & APP_SHIFT) for (size_t k = selected < (size_t)i ? selected : (size_t)i; k <= (selected > (size_t)i ? selected : (size_t)i); k++) entries[k].marked = !entries[k].dir; else if (app_mods() & APP_CTRL || x < list_x + 40) entries[i].marked = !entries[i].marked; else { for (size_t k = 0; k < count; k++) entries[k].marked = false; entries[i].marked = true; } }
        pick((size_t)i); break;
    }
}
static void chooser_draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); char text[PATH_MAX + 80]; int side = w > 560 ? SIDE_W : 0;
    if (side) { ui_fill(0, 0, side, h, UI_SIDE); ui_vhair(side - 1, 0, h); file_side_draw(UI_ID(SIDE, 0), 0, UI_HEADER + 2, side, h - 6, folder, false, 0); }
    int x = side ? side + 12 : UI_LIGHTS + 6, right = w - 12; ui_icon_button(UI_ID(UP, 0), x, 11, 30, G_UP, folder[1] ? 0 : UI_OFF, "Up"); x += 38; ui_entry(UI_ID(SEARCH, 0), right - 170, 11, 170, 30, &search, search_focus, "Search", G_SEARCH, 0); right -= 182;
    /* the last folders of the path */
    int parts = 0; for (const char* p = folder; *p; p++) parts += *p == '/' && p[1]; int from = parts > 2 ? parts - 2 : 0, room = right - x; const char* home = file_home(); size_t n = strlen(home);
    if (!strncmp(folder, home, n) && (!folder[n] || folder[n] == '/')) { int above = 0; for (const char* p = home; *p; p++) above += *p == '/' && p[1]; if (from < above) from = above; }   /* the path starts at Home */
    if (!parts) ui_txt_fit(x, 26, room, "Computer", 15, 1, UI_TEXT);
    for (int i = from; i <= parts && parts; i++) { if (!i) continue; crumb_path(parts - i, text); const char* leaf = strrchr(text, '/') + 1; bool last = i == parts; const char* label = !strcmp(text, file_home()) ? "Home" : leaf; int cw = ui_txt_w(label, 14, last) + 14; if (x + cw > right) cw = right - x; if (cw < 20) break; if (!last) { ui_hot(UI_ID(CRUMB, parts - i), x, 13, cw, 26); if (ui_over(UI_ID(CRUMB, parts - i))) ui_tint(x, 13, cw, 26, 7, 0xFFFFFF, 24); } ui_txt_fit(x + 7, 26, cw - 12, label, 14, last, last ? UI_TEXT : UI_SUB); x += cw; if (!last) { ui_glyph(G_RIGHT, x - 1, 19, 14, UI_FAINT); x += 14; } }
    ui_hair(side, UI_HEADER - 1, w - side); int foot = mode == SAVE ? FOOT + 44 : FOOT; list_x = side; list_y = UI_HEADER; list_w = w - side; list_h = h - UI_HEADER - foot; int date = list_w > 470 ? 150 : 0, size = list_w > 340 && mode != FOLDER ? 90 : 0;
    ui_scroll_range(&scroll, list_h, (int)count * ROW_H + 12); ui_clip(list_x, list_y, list_w, list_h); ui_hot(UI_ID(BLANK, 0), list_x, list_y, list_w, list_h); int top = (int)scroll.pos;
    for (size_t i = (size_t)(top / ROW_H); i < count; i++) {
        int y = list_y + 6 + (int)i * ROW_H - top; if (y >= list_y + list_h) break; struct entry* e = &entries[i]; bool on = i == selected || e->marked, strong = on && app_focused(); ui_row(UI_ID(ROW, (int)i), list_x + 8, y, list_w - 16, ROW_H - 2, on); int cy = y + ROW_H / 2 - 1, ix = list_x + 18;
        if (mode == OPEN_MULTIPLE && !e->dir) { if (e->marked) { ui_dot(ix + 8, cy, 8, 0xFFFFFF); ui_glyph(G_CHECK, ix + 1, cy - 7, 14, ui_accent); } else ui_glyph(G_CIRCLE, ix, cy - 8, 16, strong ? 0xFFFFFF : UI_FAINT); ix += 26; }
        snprintf(text, sizeof(text), "%s/%s", folder, e->name); const struct picture* p = e->kind == KIND_IMAGE && e->size < (48 << 20) && !strcasestr(e->name, ".svg") ? picture_thumb(text, e->when, 256) : NULL;
        if (p) { double k = 22.0 / (p->w > p->h ? p->w : p->h); int pw = (int)(p->w * k), ph = (int)(p->h * k); picture_draw(p, 0, 0, p->w, p->h, ix + (22 - (pw < 3 ? 3 : pw)) / 2, cy - (ph < 3 ? 3 : ph) / 2, pw < 3 ? 3 : pw, ph < 3 ? 3 : ph, 2); } else file_icon((enum file_kind)e->kind, e->name, ix + 1, cy - 10, 20);
        ui_txt_fit(ix + 32, cy, list_x + list_w - 24 - date - size - ix - 32, e->name, 14, 0, strong ? 0xFFFFFF : UI_TEXT); uint32_t sub = strong ? 0xD8E6FF : UI_SUB; if (date) { file_date_text(text, sizeof(text), e->when); ui_txt(list_x + list_w - 16 - date - size, cy, text, 13, 0, sub); } if (size && !e->dir) { file_size_text(text, sizeof(text), e->size); ui_txt_r(list_x + list_w - 24, cy, text, 13, 0, sub); }
    }
    ui_unclip(); ui_scrollbar(UI_ID(BAR, 0), w - 9, list_y, list_h, &scroll); if (!count) ui_empty(list_x + list_w / 2, list_y + list_h / 2, search.text[0] ? G_SEARCH : G_FOLDER, fault[0] ? "The folder cannot be read" : search.text[0] ? "Nothing found" : mode == FOLDER ? "No folders in here" : "No matching files", fault[0] ? fault : NULL);
    int y = h - foot; ui_hair(side, y, w - side); if (mode == SAVE) { ui_txt(side + 18, y + 30, "Name", 13, 0, UI_SUB); ui_entry(UI_ID(NAME, 0), side + 66, y + 14, w - side - 82, 34, &name, name_focus, "File name", 0, 0); y += 44; }
    if (mode == SAVE || mode == FOLDER) ui_button(UI_ID(MAKE, 0), side + 16, y + 14, 118, 32, "New folder", G_FOLDER_PLUS, 0); const char* yes = accept_label[0] ? accept_label : mode == SAVE ? "Save" : mode == FOLDER ? "Choose" : "Open"; int yw = ui_button_w(yes, 0); if (yw < 92) yw = 92; bool ready = mode == SAVE ? name.text[0] != 0 : mode == FOLDER || count > 0;
    ui_button(UI_ID(ACCEPT, 0), w - 16 - yw, y + 14, yw, 32, yes, 0, UI_PRIMARY | (ready ? 0 : UI_OFF)); ui_button(UI_ID(CANCEL, 0), w - 26 - yw - 92, y + 14, 92, 32, "Cancel", 0, 0);
    int marked = 0; for (size_t i = 0; i < count; i++) marked += entries[i].marked; if (fault[0] && count) ui_txt_fit(side + 150, y + 30, w - side - yw - 280, fault, 13, 0, UI_ORANGE); else if (marked) { snprintf(text, sizeof(text), marked == 1 ? "%d file chosen" : "%d files chosen", marked); ui_txt(side + 18, y + 30, text, 13, 0, UI_SUB); }
}
static void chooser_wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void chooser_drag(int x, int y, int phase) { static bool bar; if (!phase) bar = UI_KIND(ui_at(x, y)) == BAR; if (bar) ui_scroll_drag(&scroll, y, list_y, list_h, phase); if (phase == 2) bar = false; }
static bool chooser_tick(void) { bool changed = places_tick(), failed; char ejected[200]; if (places_ejected(ejected, sizeof(ejected), &failed)) { ui_toast(ejected); changed = true; } if (thumbs_ready()) changed = true; return changed; }
static bool cancelled(void) { finish(NULL, 1); return true; }

/* ---- prompt ---- */
static void answer(bool allow) { finish(allow ? "allow\n" : "deny\n", allow ? 0 : 1); }
static bool prompt_key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; (void)utf8; if (!app_calm(true)) return true;
    if (sym == XKB_KEY_Escape) answer(false);
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Left || sym == XKB_KEY_Right) deny_focus = !deny_focus; else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) answer(!deny_focus);
    return true;
}
static bool prompt_tick(void) { static bool shown; bool calm = app_calm(false); if (calm == shown) return false; shown = calm; return true; }   /* the buttons go on */
static void prompt_click(int id, int x, int y) { (void)id; int hit = ui_at(x, y); if (!app_calm(true)) return; if (UI_KIND(hit) == CANCEL) answer(false); if (UI_KIND(hit) == ACCEPT) answer(true); }
static void prompt_draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); ui_box(28, 54, 52, 52, 14, ui_mix_colors(UI_BG, ui_accent, 60)); ui_glyph(G_SHIELD, 40, 66, 28, ui_shade(ui_accent, 25)); ui_txt_fit(98, 66, w - 122, title, 17, 1, UI_TEXT);
    int y = 84; char copy[sizeof(body)]; snprintf(copy, sizeof(copy), "%s", body); for (char* save = NULL, *line = strtok_r(copy, "\n", &save); line && y < h - 90; line = strtok_r(NULL, "\n", &save)) y = ui_para(98, y, w - 122, line, 14, 21, UI_SUB, (h - 84 - y) / 21) + 4;
    const char* yes = accept_label[0] ? accept_label : "Allow"; int yw = ui_button_w(yes, 0); if (yw < 104) yw = 104; int wait = app_calm(false) ? 0 : UI_OFF; ui_button(UI_ID(ACCEPT, 0), w - 24 - yw, h - 56, yw, 34, yes, 0, wait | (deny_focus ? 0 : UI_PRIMARY)); ui_button(UI_ID(CANCEL, 0), w - 36 - yw - 104, h - 56, 104, 34, "Deny", 0, wait | (deny_focus ? UI_PRIMARY : 0));
}
static bool denied(void) { answer(false); return true; }
static void copy_env(char* out, size_t size, const char* key, const char* fallback) {
    const char* v = getenv(key); snprintf(out, size, "%s", v ? v : fallback);
    for (char* p = out; *p; p++) if ((unsigned char)*p < 32 && *p != '\n') *p = ' ';
}
int aurora_dialog_open(const char* kind) {
    const char* fd = getenv("AURORA_DIALOG_FD"); char* end; long n = fd ? strtol(fd, &end, 10) : -1;
    if (!fd || *end || n < 3 || n > 1024 || fcntl((int)n, F_GETFD) < 0) { fprintf(stderr, "aurora-app %s: AURORA_DIALOG_FD missing or invalid\n", kind); exit(2); }
    result_fd = (int)n;
    copy_env(title, sizeof(title), "AURORA_DIALOG_TITLE", !strcmp(kind, "prompt") ? "Permission" : "Choose a File");
    copy_env(accept_label, sizeof(accept_label), "AURORA_DIALOG_ACCEPT", "");
    if (!strcmp(kind, "prompt")) {
        static const struct app_hooks hooks = {.key = prompt_key, .close = denied, .tick = prompt_tick, .tick_ms = 100}; copy_env(body, sizeof(body), "AURORA_DIALOG_BODY", "Allow this?");
        printf("[64] AURORA DIALOG PROMPT title=%s\n", title); fflush(stdout);
        int id = window_create(title, 0, 0, 60, 14, prompt_draw, NULL); app_size(500, 240, 380, 200); app_unified(44); app_hooks(&hooks); window_set_on_click(id, prompt_click); return id;
    }
    const char* m = getenv("AURORA_DIALOG_MODE"); m = m ? m : "open";
    mode = !strcmp(m, "save") ? SAVE : !strcmp(m, "folder") ? FOLDER : !strcmp(m, "open-multiple") ? OPEN_MULTIPLE : !strcmp(m, "open") ? OPEN : -1;
    if (mode < 0) { fprintf(stderr, "aurora-app filechooser: unknown AURORA_DIALOG_MODE %s\n", m); exit(2); }
    char proposed[256]; copy_env(patterns, sizeof(patterns), "AURORA_DIALOG_PATTERNS", ""); copy_env(proposed, sizeof(proposed), "AURORA_DIALOG_NAME", ""); if (strchr(proposed, '/')) proposed[0] = 0;
    ui_edit_set(&name, proposed); name_focus = mode == SAVE; if (name_focus) { char* dot = strrchr(name.text, '.'); name.anchor = 0; name.cursor = dot && dot != name.text ? (int)(dot - name.text) : (int)strlen(name.text); }
    const char* first = getenv("AURORA_DIALOG_FOLDER"); if (!first || first[0] != '/' || !realpath(first, folder)) { if (!realpath(file_home(), folder)) strcpy(folder, "/"); }
    load(); printf("[64] AURORA DIALOG FILECHOOSER mode=%s title=%s\n", m, title); fflush(stdout);
    static const struct app_hooks hooks = {.key = chooser_key, .wheel = chooser_wheel, .drag = chooser_drag, .tick = chooser_tick, .tick_ms = 100, .close = cancelled};
    int id = window_create(title, 0, 0, 94, 38, chooser_draw, NULL); app_size(860, 560, 460, 360); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, chooser_click); return id;
}
