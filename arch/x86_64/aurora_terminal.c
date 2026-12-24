/* Terminal: a shell in every tab. The screen itself is aurora_vt.c; here are the processes, the keys, the mouse and the picture. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_file_types.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_ui.h"
#include "aurora_vt.h"
#include "../../kernel/window.h"
extern void aurora_child_disconnect(void);

enum { TAB = 1, TAB_CLOSE, NEW, SCREEN, BAR, FIND, MORE, FIND_TEXT, FIND_STEP, FIND_CLOSE };
enum { M_COPY = 1, M_PASTE, M_ALL, M_CLEAR, M_NEW, M_CLOSE, M_FIND, M_LARGER, M_SMALLER, M_SIZE, M_FILES, M_LINK };
#define TABS 12
#define BACK 0x17181C
#define INK 0xE4E6EB
#define PAD 12
struct tab {
    struct vt* vt; pid_t pid; int master; char shell[128]; uint64_t born; struct ui_scroll scroll; bool follow; unsigned dropped, bells;
    char* out; size_t out_n, out_room; char* later; uint64_t later_at;      /* later: typed when the shell shows its prompt */
    bool picked; long from_y, to_y; int from_x, to_x; int status; bool ended;       /* selection: lines counted from the first of the history */
};
static struct tab* tabs[TABS]; static int tab_count, now; static int events = -1, win_w, win_h, text_px = 14; static struct ui_mono cell; static int px0, py0, view_w, view_h, area_y; static bool finding; static struct ui_edit find; static char start_dir[PATH_MAX], asked[512]; static int closing_tab = -1;
static struct tab* T(void) { return tab_count ? tabs[now] : NULL; }
static long base(const struct tab* t) { return t->vt->history; }     /* number of the first line of the screen */

static void config(bool save) { char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/.config/aurora", file_home()); mkdir(path, 0700); strncat(path, "/terminal.conf", sizeof(path) - strlen(path) - 1); FILE* f = fopen(path, save ? "we" : "re"); if (!f) return; int v; if (save) fprintf(f, "size=%d\n", text_px); else if (fscanf(f, "size=%d", &v) == 1 && v >= 9 && v <= 32) text_px = v; fclose(f); }

/* ---- processes ---- */
static void flush_out(struct tab* t) { while (t->out_n && t->master >= 0) { ssize_t n = write(t->master, t->out, t->out_n); if (n <= 0) break; memmove(t->out, t->out + n, t->out_n -= (size_t)n); } }
static void send(struct tab* t, const char* s, size_t n) { if (!t || t->master < 0 || !n) return; if (t->out_n + n > t->out_room) { if (t->out_n + n > (16 << 20)) return; size_t r = (t->out_n + n) * 2; char* p = realloc(t->out, r); if (!p) return; t->out = p; t->out_room = r; } memcpy(t->out + t->out_n, s, n); t->out_n += n; flush_out(t); }
static void reply(void* owner, const char* s, size_t n) { send(owner, s, n); }
static void set_size(struct tab* t) { struct winsize s = {.ws_row = (unsigned short)t->vt->rows, .ws_col = (unsigned short)t->vt->cols, .ws_xpixel = (unsigned short)(t->vt->cols * cell.w), .ws_ypixel = (unsigned short)(t->vt->rows * cell.h)}; if (t->master >= 0) ioctl(t->master, TIOCSWINSZ, &s); }
static const char* pick_shell(void) { static const char* const all[] = {"/bin/bash", "/usr/bin/bash", "/bin/zsh", "/bin/sh", "/usr/bin/sh"}; struct passwd* p = getpwuid(getuid()); if (p && p->pw_shell && p->pw_shell[0] == '/' && !strstr(p->pw_shell, "nologin") && !strstr(p->pw_shell, "/false") && !access(p->pw_shell, X_OK)) return p->pw_shell; for (unsigned i = 0; i < sizeof(all) / sizeof(*all); i++) if (!access(all[i], X_OK)) return all[i]; return NULL; }
static void tab_free(struct tab* t) {
    if (t->master >= 0) { epoll_ctl(events, EPOLL_CTL_DEL, t->master, NULL); close(t->master); }
    if (t->pid > 0) { bool gone = false; for (int i = 0; i < 20 && !gone; i++) { pid_t p = waitpid(t->pid, NULL, WNOHANG); gone = p == t->pid || (p < 0 && errno == ECHILD); if (!gone) usleep(10000); } if (!gone) { kill(t->pid, SIGKILL); waitpid(t->pid, NULL, 0); } }
    vt_free(t->vt); free(t->out); free(t->later); free(t);
}
static bool tab_open(const char* folder, const char* later) {
    if (tab_count == TABS) { ui_toast("No more than 12 tabs"); return false; } const char* shell = pick_shell(); if (!shell) { ui_toast("No shell is installed"); return false; }
    struct tab* t = calloc(1, sizeof(*t)); if (!t) return false; int cols = tab_count ? T()->vt->cols : 100, rows = tab_count ? T()->vt->rows : 32, slave = -1; t->master = -1; t->follow = true; snprintf(t->shell, sizeof(t->shell), "%s", shell); t->vt = vt_new(cols, rows); if (!t->vt) { free(t); return false; } t->vt->reply = reply; t->vt->owner = t; t->born = app_ms();
    t->master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK); char* name; if (t->master < 0 || grantpt(t->master) || unlockpt(t->master) || !(name = ptsname(t->master)) || (slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) goto failed;
    set_size(t); fflush(NULL); t->pid = fork(); if (t->pid < 0) goto failed;
    if (!t->pid) {
        aurora_child_disconnect(); for (int i = 0; i < tab_count; i++) if (tabs[i]->master >= 0) close(tabs[i]->master); close(t->master); sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL); static const int sigs[] = {SIGPIPE, SIGCHLD, SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGTSTP}; for (unsigned i = 0; i < sizeof(sigs) / sizeof(*sigs); i++) signal(sigs[i], SIG_DFL);
        if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) < 0) _exit(125); for (int i = 0; i <= 2; i++) if (slave == i ? fcntl(i, F_SETFD, 0) < 0 : dup2(slave, i) != i) _exit(125); if (slave > 2) close(slave); if (folder && chdir(folder) && chdir(file_home())) {}
        setenv("TERM", "xterm-256color", 1); setenv("COLORTERM", "truecolor", 1); setenv("TERM_PROGRAM", "Aurora", 1); setenv("SHELL", shell, 1); if (!getenv("LANG") && !getenv("LC_ALL")) setenv("LANG", "C.UTF-8", 1); const char* leaf = strrchr(shell, '/') + 1; if (!strcmp(leaf, "bash") || !strcmp(leaf, "sh")) setenv("PS1", !strcmp(leaf, "sh") ? "$ " : "\\[\\e[1;32m\\]\\u\\[\\e[0m\\] \\[\\e[1;34m\\]\\w\\[\\e[0m\\] \\$ ", 0);
        char* args[] = {(char*)leaf, "-i", NULL}; execv(shell, args); perror("Start shell"); _exit(127);
    }
    close(slave); struct epoll_event e = {.events = EPOLLIN, .data.ptr = t}; epoll_ctl(events, EPOLL_CTL_ADD, t->master, &e); if (later) t->later = strdup(later); if (tab_count) memmove(tabs + now + 2, tabs + now + 1, (size_t)(tab_count - now - 1) * sizeof(*tabs)); now = tab_count ? now + 1 : 0; tabs[now] = t; tab_count++; finding = false;
    printf("[64] AURORA PTY OPEN shell=%s pid=%ld cols=%d rows=%d\n", shell, (long)t->pid, cols, rows); fflush(stdout); app_redraw(); return true;
failed: { int e2 = errno; if (slave >= 0) close(slave); t->pid = -1; tab_free(t); ui_toastf("Terminal: %s", strerror(e2)); return false; }
}
static void tab_close(int i) { if (i < 0 || i >= tab_count) return; struct tab* t = tabs[i]; memmove(tabs + i, tabs + i + 1, (size_t)(tab_count - i - 1) * sizeof(*tabs)); tab_count--; tab_free(t); if (now > i || now >= tab_count) now--; if (now < 0) now = 0; if (!tab_count) app_quit(); app_redraw(); }
static pid_t front(const struct tab* t) { pid_t p = t->master >= 0 ? tcgetpgrp(t->master) : -1; return p > 0 ? p : t->pid; }
static bool proc_name(pid_t pid, char* out, size_t n) { char path[64]; snprintf(path, sizeof(path), "/proc/%ld/comm", (long)pid); FILE* f = fopen(path, "re"); if (!f) return false; bool ok = fgets(out, (int)n, f); fclose(f); if (ok) out[strcspn(out, "\n")] = 0; return ok && out[0]; }
static bool folder_of(const struct tab* t, char* out, size_t n) { char path[64]; pid_t p[2] = {front(t), t->pid}; for (int i = 0; i < 2; i++) { snprintf(path, sizeof(path), "/proc/%ld/cwd", (long)p[i]); ssize_t k = readlink(path, out, n - 1); if (k > 0) { out[k] = 0; return true; } } return false; }
static void label_of(const struct tab* t, char* out, size_t n) {
    char dir[PATH_MAX], name[64]; pid_t f = front(t); if (f != t->pid && proc_name(f, name, sizeof(name))) { snprintf(out, n, "%s", name); return; } const char* s = strrchr(t->shell, '/') + 1; if (!folder_of(t, dir, sizeof(dir))) { snprintf(out, n, "%s", t->vt->title[0] ? t->vt->title : s); return; }
    if (!strcmp(dir, file_home())) snprintf(out, n, "Home"); else { const char* l = strrchr(dir, '/'); snprintf(out, n, "%s", l && l[1] ? l + 1 : dir); }
}
static bool busy(const struct tab* t, char* name, size_t n) { pid_t f = front(t); return t->pid > 0 && f > 0 && f != t->pid && proc_name(f, name, n); }
static void close_answer(bool yes) { if (!yes) return; if (closing_tab < 0) app_quit(); else tab_close(closing_tab); }
static void close_ask(int i) { char name[64], text[160]; closing_tab = i; if (busy(tabs[i], name, sizeof(name))) { snprintf(text, sizeof(text), "\"%s\" is still running in it and will be ended.", name); ui_ask("Close this tab?", text, "Close", UI_DANGER, close_answer); } else tab_close(i); }
static bool closing(void) { char name[64], text[160]; int n = 0; for (int i = 0; i < tab_count; i++) if (busy(tabs[i], name, sizeof(name))) n++; if (!n) return true; closing_tab = -1; if (n == 1) snprintf(text, sizeof(text), "\"%s\" is still running and will be ended.", name); else snprintf(text, sizeof(text), "%d programs are still running and will be ended.", n); ui_ask("Close the terminal?", text, "Close", UI_DANGER, close_answer); return false; }

/* ---- the text on the screen ---- */
static const struct vt_line* line_at(const struct tab* t, long n) { long r = n - base(t); return r < t->vt->rows && r >= -t->vt->history ? vt_at(t->vt, (int)r) : NULL; }
static bool letter(uint32_t c) { return c > 127 || isalnum((int)c) || (c && strchr("_-./~:@%+=?&#,", (int)c)); }
static void order(const struct tab* t, long* y0, int* x0, long* y1, int* x1) { bool swap = t->from_y > t->to_y || (t->from_y == t->to_y && t->from_x > t->to_x); *y0 = swap ? t->to_y : t->from_y; *x0 = swap ? t->to_x : t->from_x; *y1 = swap ? t->from_y : t->to_y; *x1 = swap ? t->from_x : t->to_x; }
static char* text_of(const struct tab* t, long y0, int x0, long y1, int x1, size_t* size) {     /* cells x0 (in) .. x1 (out) */
    size_t n = 0, room = 4096; char* s = malloc(room); if (!s) return NULL;
    for (long y = y0; y <= y1; y++) { const struct vt_line* l = line_at(t, y); if (!l) continue; int a = y == y0 ? x0 : 0, b = y == y1 ? x1 : l->n; if (b > l->n) b = l->n; if (!l->wrapped) while (b > a && l->cells[b - 1].ch == ' ') b--; if (n + (size_t)(b > a ? b - a : 0) * 8 + 8 > room) { room = room * 2 + (size_t)(b > a ? b - a : 0) * 8; char* p = realloc(s, room); if (!p) break; s = p; }
        for (int x = a; x < b; x++) { if (l->cells[x].style & VT_TAIL) continue; n += (size_t)vt_utf8(s + n, l->cells[x].ch ? l->cells[x].ch : ' '); if (l->cells[x].mark) n += (size_t)vt_utf8(s + n, l->cells[x].mark); } if (y < y1 && !l->wrapped) s[n++] = '\n'; }
    s[n] = 0; *size = n; return s;
}
static void copy(struct tab* t) { if (!t || !t->picked) return; long y0, y1; int x0, x1; size_t n; order(t, &y0, &x0, &y1, &x1); char* s = text_of(t, y0, x0, y1, x1, &n); if (s && n) { app_copy(s, n); ui_toast("Copied"); } free(s); }
static char* waiting; static size_t waiting_n;
static void paste_now(bool yes) { struct tab* t = T(); if (yes && t && waiting) { if (t->vt->paste) send(t, "\033[200~", 6); send(t, waiting, waiting_n); if (t->vt->paste) send(t, "\033[201~", 6); t->follow = true; } free(waiting); waiting = NULL; }
static void pasted(const char* s, size_t n) {
    struct tab* t = T(); if (!t || !n) return; free(waiting); if (!(waiting = malloc(n + 1))) return; waiting_n = 0; int lines = 0; for (size_t i = 0; i < n; i++) { unsigned char c = (unsigned char)s[i]; if (c == '\n' && i && s[i - 1] == '\r') continue; if (c == '\n' || c == '\r') { waiting[waiting_n++] = '\r'; lines++; } else if (c >= 32 || c == '\t') { if (c != 127) waiting[waiting_n++] = (char)c; } }
    if (lines && !t->vt->paste && !t->vt->alternate) { snprintf(asked, sizeof(asked), "The text has %d line%s. The shell runs each line as soon as it is pasted.", lines + (waiting_n && waiting[waiting_n - 1] != '\r'), lines > 1 ? "s" : ""); ui_ask("Paste several lines?", asked, "Paste", 0, paste_now); } else paste_now(true);
}
static void to_line(struct tab* t, long y) { double at = (double)y * cell.h; if (at < t->scroll.target || at + cell.h > t->scroll.target + view_h) { t->scroll.target = at - view_h / 2.0; if (t->scroll.target < 0) t->scroll.target = 0; t->follow = false; } }
static bool match_in(const struct tab* t, long y, const char* s, int from, int direction, int* x0, int* x1) {     /* a match in one line; cells */
    const struct vt_line* l = line_at(t, y); size_t m = strlen(s), n = 0; static char buf[8192]; static int at[8192]; if (!l || !m) return false; for (int x = 0; x < l->n && n + 8 < sizeof(buf); x++) { if (l->cells[x].style & VT_TAIL) continue; int k = vt_utf8(buf + n, l->cells[x].ch ? l->cells[x].ch : ' '); for (int i = 0; i < k; i++) at[n + (size_t)i] = x; n += (size_t)k; }
    bool found = false; at[n] = l->n; for (size_t i = 0; i + m <= n; i++) if (!strncasecmp(buf + i, s, m)) { if (direction > 0 ? at[i] >= from : at[i] < from) { *x0 = at[i]; *x1 = at[i + m - 1] + 1; found = true; if (direction > 0) return true; } } return found;
}
static void find_step(int direction, bool fresh) {
    struct tab* t = T(); if (!t || !find.text[0]) return; long last = base(t) + t->vt->rows - 1, y = t->picked && !fresh ? t->from_y : direction < 0 ? last : 0; int from = t->picked && !fresh ? t->from_x + (direction > 0) : direction < 0 ? INT_MAX : 0, a, b;
    for (long k = 0; k <= last + 1; k++) { if (match_in(t, y, find.text, from, direction, &a, &b)) { t->picked = true; t->from_y = t->to_y = y; t->from_x = a; t->to_x = b; to_line(t, y); return; } y += direction; if (y < 0) y = last; if (y > last) y = 0; from = direction < 0 ? INT_MAX : 0; } t->picked = false; if (!fresh) ui_toastf("\"%.60s\" is not in this terminal", find.text);
}

/* ---- drawing ---- */
static uint32_t rgb(uint32_t c, uint32_t none) {
    static const uint32_t base16[16] = {0x2B2E36, 0xFF6B70, 0x5FD38D, 0xF2C55C, 0x6AA5FF, 0xC792EA, 0x56CFE1, 0xD3D7DF, 0x6B7180, 0xFF8B8F, 0x8CE9A6, 0xFFD97D, 0x93BEFF, 0xDDB0FF, 0x8CE6F0, 0xFFFFFF}; if (!c) return none; if (c & VT_RGB) return c & 0xFFFFFF; int n = c & 255; if (n < 16) return base16[n]; if (n >= 232) return (uint32_t)(8 + 10 * (n - 232)) * 0x010101u; static const unsigned step[] = {0, 95, 135, 175, 215, 255}; n -= 16; return step[n / 36] << 16 | step[n / 6 % 6] << 8 | step[n % 6];
}
static void draw_line(const struct tab* t, const struct vt_line* l, long number, int py, bool cursor) {
    struct vt* v = t->vt; long y0 = 0, y1 = -1; int x0 = 0, x1 = 0, pick_a = 0, pick_b = 0; if (t->picked) order(t, &y0, &x0, &y1, &x1); if (t->picked && number >= y0 && number <= y1) { pick_a = number == y0 ? x0 : 0; pick_b = number == y1 ? x1 : v->cols; }
    int marks[32][2], mark_n = 0; if (finding && find.text[0]) for (int from = 0, a, b; mark_n < 32 && match_in(t, number, find.text, from, 1, &a, &b); from = b > a ? b : a + 1) { marks[mark_n][0] = a; marks[mark_n++][1] = b; }
    static uint32_t fgs[1024], bgs[1024]; int cols = v->cols < 1024 ? v->cols : 1024, n = l->n < cols ? l->n : cols; uint32_t page = v->reverse ? INK : BACK, ink = v->reverse ? BACK : INK;
    for (int x = 0; x < cols; x++) {
        const struct vt_cell* c = x < n ? &l->cells[x] : NULL; uint32_t fg = ink, bg = page; if (c) { uint32_t f = c->fg; if ((c->style & VT_BOLD) && (f & VT_INDEXED) && (f & 255) < 8) f += 8; fg = rgb(f, ink); bg = rgb(c->bg, page); if (c->style & VT_INVERSE) { uint32_t s = fg; fg = bg; bg = s; } if (c->style & VT_DIM) fg = ui_mix_colors(fg, bg, 115); if (c->style & VT_HIDDEN) fg = bg; }
        for (int k = 0; k < mark_n; k++) if (x >= marks[k][0] && x < marks[k][1]) { bg = 0x6B5310; fg = 0xFFF3C4; } if (x >= pick_a && x < pick_b) { bg = ui_mix_colors(BACK, ui_accent, 130); fg = 0xFFFFFF; } fgs[x] = fg; bgs[x] = bg;
    }
    if (cursor && app_focused() && v->shape < 3 && v->x < cols) { int k = v->x; bgs[k] = 0xC9D4EA; fgs[k] = BACK; if (k + 1 < n && (l->cells[k].style & VT_WIDE)) { bgs[k + 1] = bgs[k]; } }
    for (int x = 0; x < cols;) { int e = x + 1; while (e < cols && bgs[e] == bgs[x]) e++; if (bgs[x] != BACK) ui_phys_fill(px0 + x * cell.w, py, (e - x) * cell.w, cell.h, bgs[x]); x = e; }
    int thin = cell.h / 15 < 1 ? 1 : cell.h / 15;
    for (int x = 0; x < n; x++) { const struct vt_cell* c = &l->cells[x]; if (c->style & VT_TAIL) continue; int w = c->style & VT_WIDE ? 2 : 1, px = px0 + x * cell.w; if (c->ch > ' ') ui_mono_char(&cell, px, py, c->ch, w, c->style & VT_BOLD, fgs[x]); if (c->mark) ui_mono_char(&cell, px, py, c->mark, w, 0, fgs[x]); if (c->style & VT_UNDER) ui_phys_fill(px, py + cell.base + thin + 1, cell.w * w, thin, fgs[x]); if (c->style & VT_STRIKE) ui_phys_fill(px, py + cell.base - cell.h / 5, cell.w * w, thin, fgs[x]); }
    if (cursor && v->x < cols) { int px = px0 + v->x * cell.w; uint32_t k = 0xC9D4EA; if (!app_focused()) { ui_phys_fill(px, py, cell.w, thin, k); ui_phys_fill(px, py + cell.h - thin, cell.w, thin, k); ui_phys_fill(px, py, thin, cell.h, k); ui_phys_fill(px + cell.w - thin, py, thin, cell.h, k); } else if (v->shape == 3 || v->shape == 4) ui_phys_fill(px, py + cell.h - thin * 2, cell.w, thin * 2, k); else if (v->shape >= 5) ui_phys_fill(px, py, thin * 2, cell.h, k); }
}
static void draw_tabs(int right) {
    int x = UI_LIGHTS + 4, w = right - x; char label[256]; if (tab_count < 2) { struct tab* t = T(); char dir[PATH_MAX] = ""; if (!t) return; label_of(t, label, sizeof(label)); if (folder_of(t, dir, sizeof(dir))) { size_t h = strlen(file_home()); if (!strncmp(dir, file_home(), h) && (!dir[h] || dir[h] == '/')) { memmove(dir + 1, dir + h, strlen(dir + h) + 1); dir[0] = '~'; } } if (front(t) == t->pid) snprintf(label, sizeof(label), "%.250s", !strcmp(dir, "~") ? "Home" : dir[0] ? dir : "Terminal"); else { size_t n = strlen(label); snprintf(label + n, sizeof(label) - n, "  -  %.180s", dir); } int cx = win_w / 2, half = cx - x < right - cx ? cx - x : right - cx; if (half < 60) ui_txt_fit(x + 6, 26, w - 12, label, 14, 1, UI_SUB); else ui_txt_fit_c(cx, 26, half * 2 - 16, label, 14, 1, 0xC6C9D1); return; }
    int each = w / tab_count; if (each > 200) each = 200;
    for (int i = 0; i < tab_count; i++, x += each) { int id = UI_ID(TAB, i); bool on = i == now, over; ui_hot(id, x, 9, each - 4, 34); over = ui_over(id) || ui_over(UI_ID(TAB_CLOSE, i)); if (on) ui_tint(x, 9, each - 4, 34, 8, 0xFFFFFF, 30); else if (over) ui_tint(x, 9, each - 4, 34, 8, 0xFFFFFF, 14); label_of(tabs[i], label, sizeof(label)); bool cross = each > 70 && (over || on); ui_txt_fit(x + 12, 26, each - 22 - (cross ? 24 : 0), label, 13, on, on ? UI_TEXT : UI_SUB); if (cross) ui_icon_button(UI_ID(TAB_CLOSE, i), x + each - 30, 15, 22, G_CLOSE, 0, "Close tab (Ctrl+Shift+W)"); }
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h, right = w - 10; ui_fill(0, 0, w, h, BACK); ui_fill(0, 0, w, UI_HEADER, 0x212227); ui_hair(0, UI_HEADER - 1, w);
    ui_icon_button(UI_ID(MORE, 0), right - 32, 10, 32, G_MORE, 0, "More"); ui_icon_button(UI_ID(NEW, 0), right - 66, 10, 32, G_PLUS, 0, "New tab (Ctrl+Shift+T)"); draw_tabs(right - 74); int y = UI_HEADER; struct tab* t = T();
    if (finding) { int f = w - 24 - 118; if (f > 420) f = 420; ui_fill(0, y, w, 44, 0x212227); ui_hair(0, y + 43, w); ui_entry(UI_ID(FIND_TEXT, 0), 12, y + 7, f, 30, &find, true, "Find in this terminal", G_SEARCH, 0); ui_icon_button(UI_ID(FIND_STEP, 0), 20 + f, y + 7, 30, G_UP, 0, "Older (Enter)"); ui_icon_button(UI_ID(FIND_STEP, 1), 52 + f, y + 7, 30, G_DOWN, 0, "Newer (Shift+Enter)"); ui_icon_button(UI_ID(FIND_CLOSE, 0), w - 42, y + 7, 30, G_CLOSE, 0, "Close (Esc)"); y += 44; }
    area_y = y; ui_mono_metrics(&cell, text_px); px0 = ui_to_phys_x(PAD); py0 = ui_to_phys_y(y + 6); view_w = ui_to_phys_x(w - PAD) - px0; view_h = ui_to_phys_y(h - 6) - py0; ui_hot(UI_ID(SCREEN, 0), 0, y, w, h - y); ui_hand(t && t->vt->mouse ? UI_CURSOR_ARROW : UI_CURSOR_TEXT); if (!t) { ui_empty(w / 2, h / 2, G_TERMINAL, "No shell", "Install bash to use the terminal."); return; }
    int cols = view_w / cell.w, rows = view_h / cell.h; if (cols < 10) cols = 10; if (rows < 2) rows = 2; view_h = rows * cell.h; struct vt* v = t->vt; if (cols != v->cols || rows != v->rows) { vt_resize(v, cols, rows); set_size(t); t->picked = false; t->dropped = v->dropped; }
    if (t->dropped != v->dropped) { unsigned gone = v->dropped - t->dropped; t->dropped = v->dropped; if (!t->follow) { t->scroll.pos -= (double)gone * cell.h; t->scroll.target -= (double)gone * cell.h; if (t->scroll.pos < 0) t->scroll.pos = 0; if (t->scroll.target < 0) t->scroll.target = 0; } t->from_y -= gone; t->to_y -= gone; if (t->from_y < 0 || t->to_y < 0) t->picked = false; }
    int total = v->alternate ? rows * cell.h : (v->history + rows) * cell.h; if (t->follow || v->alternate) t->scroll.pos = t->scroll.target = total - view_h; ui_scroll_range(&t->scroll, view_h, total); int top = v->alternate ? v->history * cell.h : (int)t->scroll.pos; long first = top / cell.h; if (!v->alternate && t->scroll.target >= total - view_h - 1 && t->scroll.pos >= total - view_h - 1) t->follow = true;
    ui_clip(0, y, w, h - y); for (long i = first; i <= first + rows; i++) { const struct vt_line* l = line_at(t, i); int py = py0 + (int)(i * cell.h - top); if (!l || py >= py0 + view_h + cell.h / 2) break; if (i == first + rows && top % cell.h == 0) break; draw_line(t, l, i, py, !v->hidden && i - base(t) == v->y); } ui_unclip(); if (!v->alternate) ui_scrollbar(UI_ID(BAR, 0), w - 9, y, h - y, &t->scroll);
}

/* ---- the mouse ---- */
static void cell_at(const struct tab* t, int x, int y, long* line, int* column, bool half) { int top = t->vt->alternate ? t->vt->history * cell.h : (int)t->scroll.pos, px = ui_to_phys_x(x) - px0 + (half ? cell.w / 2 : 0), py = ui_to_phys_y(y) - py0; if (py < 0) py = 0; if (py >= view_h) py = view_h - 1; *line = (py + top) / cell.h; int c = px < 0 ? 0 : px / cell.w; *column = c > t->vt->cols - !half ? t->vt->cols - !half : c; }
static void report(struct tab* t, int button, int x, int y, bool down) { long line; int col; cell_at(t, x, y, &line, &col, false); int row = (int)(line - base(t)); if (row < 0) row = 0; if (row >= t->vt->rows) row = t->vt->rows - 1; unsigned m = app_mods(); button += (m & APP_ALT ? 8 : 0) + (m & APP_CTRL ? 16 : 0); char s[48]; if (t->vt->sgr_mouse) snprintf(s, sizeof(s), "\033[<%d;%d;%d%c", button, col + 1, row + 1, down ? 'M' : 'm'); else { if (col > 222 || row > 222) return; snprintf(s, sizeof(s), "\033[M%c%c%c", 32 + (down ? button : 3), 33 + col, 33 + row); } send(t, s, strlen(s)); }
static bool reports(const struct tab* t) { return t && t->vt->mouse && !(app_mods() & APP_SHIFT); }
static bool link_at(const struct tab* t, long y, int x, char* out, size_t n) {
    const struct vt_line* l = line_at(t, y); if (!l || x >= l->n) return false; int a = x, b = x; static const char stops[] = " \"'<>`|()[]{}"; while (a > 0 && l->cells[a - 1].ch < 128 && l->cells[a - 1].ch && !strchr(stops, (int)l->cells[a - 1].ch)) a--; while (b < l->n && l->cells[b].ch < 128 && l->cells[b].ch && !strchr(stops, (int)l->cells[b].ch)) b++; while (b > a && strchr(".,;:!", (int)l->cells[b - 1].ch)) b--;
    size_t k = 0; for (int i = a; i < b && k < n - 1; i++) out[k++] = (char)l->cells[i].ch; out[k] = 0; char* p = strstr(out, "https://"); if (!p) p = strstr(out, "http://"); if (!p) return false; memmove(out, p, strlen(p) + 1); return true;
}
static void open_link(const char* url) { if (!app_start_browser(url)) ui_toast("No web browser is installed"); }
static struct { int what; long y0, y1; int x0, x1, clicks, x, y; bool moved; } grab;
static void word_at(const struct tab* t, long y, int x, int* a, int* b) { const struct vt_line* l = line_at(t, y); *a = x; *b = x + 1; if (!l || x >= l->n) return; bool kind = letter(l->cells[x].ch); while (*a > 0 && letter(l->cells[*a - 1].ch) == kind && (kind || l->cells[*a - 1].ch == l->cells[x].ch)) (*a)--; while (*b < l->n && letter(l->cells[*b].ch) == kind && (kind || l->cells[*b].ch == l->cells[x].ch)) (*b)++; }
static void drag(int x, int y, int phase) {
    struct tab* t = T(); if (!t) return; long line; int col;
    if (phase == 0) {
        int hit = ui_at(x, y); grab.what = UI_KIND(hit); if (grab.what == BAR) { t->follow = false; ui_scroll_drag(&t->scroll, y, area_y, win_h - area_y, 0); return; } if (grab.what == TAB) { grab.x = UI_INDEX(hit); return; } if (grab.what != SCREEN) return; if (reports(t)) { grab.what = -1; report(t, 0, x, y, true); return; }
        char url[1024]; cell_at(t, x, y, &line, &col, false); if ((app_mods() & APP_CTRL) && link_at(t, line, col, url, sizeof(url))) { grab.what = 0; open_link(url); return; } grab.clicks = app_clicks() > 3 ? 3 : app_clicks(); grab.moved = false; cell_at(t, x, y, &line, &col, grab.clicks == 1);
        if ((app_mods() & APP_SHIFT) && t->picked) { t->to_y = line; t->to_x = col; grab.y0 = t->from_y; grab.x0 = t->from_x; return; } grab.y0 = grab.y1 = line; grab.x0 = grab.x1 = col; if (grab.clicks == 2) word_at(t, line, col, &grab.x0, &grab.x1); if (grab.clicks == 3) { grab.x0 = 0; grab.x1 = t->vt->cols; const struct vt_line* l; while ((l = line_at(t, grab.y0 - 1)) && l->wrapped) grab.y0--; while ((l = line_at(t, grab.y1)) && l->wrapped) grab.y1++; } t->from_y = grab.y0; t->from_x = grab.x0; t->to_y = grab.y1; t->to_x = grab.x1; t->picked = grab.clicks > 1;
    } else if (phase == 1) {
        if (grab.what == BAR) { ui_scroll_drag(&t->scroll, y, area_y, win_h - area_y, 1); t->follow = false; } else if (grab.what == -1) { if (t->vt->mouse >= 1002) { static int lx, ly; long l2; int c2; cell_at(t, x, y, &l2, &c2, false); if (c2 != lx || (int)l2 != ly) { lx = c2; ly = (int)l2; report(t, 32, x, y, true); } } }
        else if (grab.what == TAB) { int hit = ui_at(x, y); if (UI_KIND(hit) == TAB && UI_INDEX(hit) != now && UI_INDEX(hit) < tab_count) { int to = UI_INDEX(hit); struct tab* m = tabs[now]; tabs[now] = tabs[to]; tabs[to] = m; now = to; } }
        else if (grab.what == SCREEN) { if (y < area_y) { t->follow = false; ui_scroll_by(&t->scroll, -cell.h * 2); } else if (y > win_h - 6) ui_scroll_by(&t->scroll, cell.h * 2); cell_at(t, x, y, &line, &col, grab.clicks == 1); int a = col, b = col; if (grab.clicks == 2) word_at(t, line, col, &a, &b); if (grab.clicks == 3) { a = 0; b = t->vt->cols; } bool before = line < grab.y0 || (line == grab.y0 && a < grab.x0); t->from_y = before ? grab.y1 : grab.y0; t->from_x = before ? grab.x1 : grab.x0; t->to_y = line; t->to_x = before ? a : b; t->picked = t->from_y != t->to_y || t->from_x != t->to_x; }
    } else { if (grab.what == -1) report(t, 0, x, y, false); grab.what = 0; }
    app_redraw();
}
static void wheel(int x, int y, int dx, int dy) {
    (void)dx; struct tab* t = T(); if (!t) return; static int rest; if (reports(t)) { rest += dy; while (abs(rest) >= 35) { report(t, rest > 0 ? 65 : 64, x, y, true); rest += rest > 0 ? -35 : 35; } return; }
    if (t->vt->alternate) { rest += dy; while (abs(rest) >= 24) { send(t, t->vt->app_cursor ? (rest > 0 ? "\033OB" : "\033OA") : (rest > 0 ? "\033[B" : "\033[A"), 3); rest += rest > 0 ? -24 : 24; } return; } t->follow = false; ui_scroll_by(&t->scroll, dy * ui_phys_scale() / 120);
}
static void set_text(int px) { if (px >= 9 && px <= 32) { text_px = px; config(true); } }
static char link_text[1024];
static void menu_pick(int id) {
    struct tab* t = T(); switch (id) { case M_COPY: copy(t); break; case M_PASTE: app_paste(pasted); break; case M_ALL: if (t) { t->picked = true; t->from_y = 0; t->from_x = 0; t->to_y = base(t) + t->vt->rows - 1; t->to_x = t->vt->cols; } break; case M_CLEAR: if (t) { vt_clear(t->vt); t->picked = false; t->follow = true; } break; case M_NEW: { char dir[PATH_MAX]; tab_open(t && folder_of(t, dir, sizeof(dir)) ? dir : start_dir, NULL); break; } case M_CLOSE: close_ask(now); break; case M_FIND: finding = true; ui_edit_all(&find); break;
        case M_LARGER: set_text(text_px + 1); break; case M_SMALLER: set_text(text_px - 1); break; case M_SIZE: set_text(14); break; case M_FILES: { char dir[PATH_MAX]; if (t && folder_of(t, dir, sizeof(dir))) app_start_aurora("files", dir); break; } case M_LINK: open_link(link_text); break; } app_redraw();
}
static void context(int x, int y) {
    struct tab* t = T(); int hit = ui_at(x, y); if (!t || UI_KIND(hit) != SCREEN) return; if (reports(t)) { report(t, 2, x, y, true); report(t, 2, x, y, false); return; } long line; int col; cell_at(t, x, y, &line, &col, false); struct ui_item m[12]; int n = 0; if (link_at(t, line, col, link_text, sizeof(link_text))) { m[n++] = (struct ui_item){M_LINK, "Open link", G_GLOBE, 0, "Ctrl+Click"}; m[n++] = (struct ui_item){0, NULL, 0, 0, NULL}; }
    m[n++] = (struct ui_item){M_COPY, "Copy", G_COPY, t->picked ? 0 : UI_OFF, "Ctrl+Shift+C"}; m[n++] = (struct ui_item){M_PASTE, "Paste", G_PASTE, 0, "Ctrl+Shift+V"}; m[n++] = (struct ui_item){M_ALL, "Select all", G_CHECK, 0, NULL}; m[n++] = (struct ui_item){0, NULL, 0, 0, NULL}; m[n++] = (struct ui_item){M_FIND, "Find...", G_SEARCH, 0, "Ctrl+Shift+F"}; m[n++] = (struct ui_item){M_CLEAR, "Clear", G_ERASER, 0, "Ctrl+Shift+K"}; m[n++] = (struct ui_item){M_FILES, "Open folder in Files", G_FOLDER, 0, NULL}; ui_menu(x, y, m, n, menu_pick);
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit); switch (UI_KIND(hit)) { case TAB: if (i < tab_count) now = i; break; case TAB_CLOSE: close_ask(i); break; case NEW: menu_pick(M_NEW); break; case FIND_TEXT: ui_edit_click(&find, hit, x); break; case FIND_STEP: find_step(i ? 1 : -1, false); break; case FIND_CLOSE: finding = false; break;
        case MORE: { static const struct ui_item m[] = {{M_NEW, "New tab", G_PLUS, 0, "Ctrl+Shift+T"}, {M_CLOSE, "Close tab", G_CLOSE, 0, "Ctrl+Shift+W"}, {0, NULL, 0, 0, NULL}, {M_FIND, "Find...", G_SEARCH, 0, "Ctrl+Shift+F"}, {M_CLEAR, "Clear", G_ERASER, 0, "Ctrl+Shift+K"}, {M_FILES, "Open folder in Files", G_FOLDER, 0, NULL}, {0, NULL, 0, 0, NULL}, {M_LARGER, "Larger text", G_ZOOM_IN, 0, "Ctrl++"}, {M_SMALLER, "Smaller text", G_ZOOM_OUT, 0, "Ctrl+-"}, {M_SIZE, "Normal size", G_TYPE, 0, "Ctrl+0"}}; ui_menu(win_w - 40, UI_HEADER - 6, m, 10, menu_pick); break; } }
}

/* ---- keys ---- */
static void typed(struct tab* t, const char* s, size_t n) { send(t, s, n); t->follow = true; t->picked = false; }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    struct tab* t = T(); bool ctrl = mods & APP_CTRL, shift = mods & APP_SHIFT, alt = mods & APP_ALT; uint32_t low = sym >= XKB_KEY_A && sym <= XKB_KEY_Z ? sym + 32 : sym; char s[64];
    if (ctrl && shift) switch (low) { case XKB_KEY_c: copy(t); return true; case XKB_KEY_v: app_paste(pasted); return true; case XKB_KEY_t: case XKB_KEY_n: menu_pick(M_NEW); return true; case XKB_KEY_w: close_ask(now); return true; case XKB_KEY_f: menu_pick(M_FIND); return true; case XKB_KEY_k: menu_pick(M_CLEAR); return true; case XKB_KEY_a: menu_pick(M_ALL); return true; }
    if (ctrl && !alt) { if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down) { if (tab_count) now = (now + (sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Page_Up || shift ? tab_count - 1 : 1)) % tab_count; return true; } if (sym == XKB_KEY_plus || sym == XKB_KEY_equal || sym == XKB_KEY_KP_Add) { set_text(text_px + 1); return true; } if ((sym == XKB_KEY_minus && !shift) || sym == XKB_KEY_KP_Subtract) { set_text(text_px - 1); return true; } if (sym == XKB_KEY_0) { set_text(14); return true; } }
    if (alt && !ctrl && sym >= XKB_KEY_1 && sym <= XKB_KEY_9 && tab_count > 1) { int i = (int)(sym - XKB_KEY_1); if (i < tab_count) now = i; return true; }
    if (finding) { if (sym == XKB_KEY_Escape) { finding = false; return true; } if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { find_step(shift ? 1 : -1, false); return true; } if (sym == XKB_KEY_Up || sym == XKB_KEY_Down) { find_step(sym == XKB_KEY_Up ? -1 : 1, false); return true; } char before[sizeof(find.text)]; strcpy(before, find.text); if (ui_edit_key(&find, sym, mods, utf8)) { if (strcmp(before, find.text)) find_step(-1, true); return true; } }
    if (!t) return false; struct vt* v = t->vt; if (sym == XKB_KEY_Insert && shift) { app_paste(pasted); return true; } if (sym == XKB_KEY_Insert && ctrl) { copy(t); return true; } if (low == XKB_KEY_v && ctrl && !alt && !v->alternate) { app_paste(pasted); return true; } if (low == XKB_KEY_c && ctrl && !alt && t->picked) { copy(t); t->picked = false; return true; }
    if (shift && !v->alternate && (sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down || sym == XKB_KEY_Home || sym == XKB_KEY_End)) { t->follow = false; ui_scroll_by(&t->scroll, sym == XKB_KEY_Page_Up ? -view_h + cell.h : sym == XKB_KEY_Page_Down ? view_h - cell.h : sym == XKB_KEY_Home ? -(1 << 28) : 1 << 28); return true; }
    int m = 1 + shift + 2 * alt + 4 * ctrl; static const struct { uint32_t sym; char end; short number; } keys[] = {{XKB_KEY_Up, 'A', 0}, {XKB_KEY_Down, 'B', 0}, {XKB_KEY_Right, 'C', 0}, {XKB_KEY_Left, 'D', 0}, {XKB_KEY_Home, 'H', 0}, {XKB_KEY_End, 'F', 0}, {XKB_KEY_KP_Up, 'A', 0}, {XKB_KEY_KP_Down, 'B', 0}, {XKB_KEY_KP_Right, 'C', 0}, {XKB_KEY_KP_Left, 'D', 0}, {XKB_KEY_KP_Home, 'H', 0}, {XKB_KEY_KP_End, 'F', 0}, {XKB_KEY_F1, 'P', 1}, {XKB_KEY_F2, 'Q', 1}, {XKB_KEY_F3, 'R', 1}, {XKB_KEY_F4, 'S', 1}, {XKB_KEY_Insert, '~', 2}, {XKB_KEY_Delete, '~', 3}, {XKB_KEY_KP_Delete, '~', 3}, {XKB_KEY_Page_Up, '~', 5}, {XKB_KEY_Page_Down, '~', 6}, {XKB_KEY_KP_Page_Up, '~', 5}, {XKB_KEY_KP_Page_Down, '~', 6}, {XKB_KEY_F5, '~', 15}, {XKB_KEY_F6, '~', 17}, {XKB_KEY_F7, '~', 18}, {XKB_KEY_F8, '~', 19}, {XKB_KEY_F9, '~', 20}, {XKB_KEY_F10, '~', 21}, {XKB_KEY_F11, '~', 23}, {XKB_KEY_F12, '~', 24}};
    for (unsigned i = 0; i < sizeof(keys) / sizeof(*keys); i++) if (keys[i].sym == sym) { if (keys[i].end == '~') snprintf(s, sizeof(s), m > 1 ? "\033[%d;%d~" : "\033[%d~", keys[i].number, m); else if (m > 1) snprintf(s, sizeof(s), "\033[1;%d%c", m, keys[i].end); else snprintf(s, sizeof(s), "\033%c%c", keys[i].number || v->app_cursor ? 'O' : '[', keys[i].end); typed(t, s, strlen(s)); return true; }
    switch (sym) { case XKB_KEY_BackSpace: typed(t, ctrl || alt ? "\033\177" : "\177", ctrl || alt ? 2 : 1); return true; case XKB_KEY_Return: case XKB_KEY_KP_Enter: typed(t, alt ? "\033\r" : "\r", alt ? 2 : 1); return true; case XKB_KEY_Tab: typed(t, "\t", 1); return true; case XKB_KEY_ISO_Left_Tab: typed(t, "\033[Z", 3); return true; case XKB_KEY_Escape: typed(t, "\033", 1); return true; }
    if (ctrl) { int c = -1; if (low >= XKB_KEY_a && low <= XKB_KEY_z) c = (int)(low - XKB_KEY_a) + 1; else switch (sym) { case XKB_KEY_space: case XKB_KEY_2: case XKB_KEY_at: c = 0; break; case XKB_KEY_bracketleft: case XKB_KEY_3: c = 27; break; case XKB_KEY_backslash: case XKB_KEY_4: c = 28; break; case XKB_KEY_bracketright: case XKB_KEY_5: c = 29; break; case XKB_KEY_asciicircum: case XKB_KEY_6: c = 30; break; case XKB_KEY_underscore: case XKB_KEY_slash: case XKB_KEY_7: c = 31; break; case XKB_KEY_8: c = 127; break; } if (c < 0) return false; s[0] = 27; s[1] = (char)c; typed(t, alt ? s : s + 1, alt ? 2 : 1); return true; }
    if (utf8 && *utf8 && ((unsigned char)*utf8 >= 32)) { size_t n = strlen(utf8); if (n > 32) return false; s[0] = 27; memcpy(s + 1, utf8, n); typed(t, alt ? s : s + 1, alt ? n + 1 : n); return true; }
    return false;
}
static bool tick(void) {
    static uint64_t looked; static bool was; bool changed = false; uint64_t begin = app_ms(); static uint8_t data[65536];
    for (int i = 0; i < tab_count; i++) {
        struct tab* t = tabs[i]; int status = 0; bool ended = false; if (t->pid > 0) { pid_t p = waitpid(t->pid, &status, WNOHANG); ended = p == t->pid || (p < 0 && errno == ECHILD); } flush_out(t);
        while (t->master >= 0) { ssize_t n = read(t->master, data, sizeof(data)); if (n > 0) { vt_feed(t->vt, data, (size_t)n); t->later_at = app_ms() + 150; if (i == now) changed = true; if (app_ms() - begin > 10) break; continue; } if (n < 0 && errno == EINTR) continue; if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break; epoll_ctl(events, EPOLL_CTL_DEL, t->master, NULL); close(t->master); t->master = -1; }
        if (t->later && t->later_at && app_ms() >= t->later_at) { send(t, t->later, strlen(t->later)); free(t->later); t->later = NULL; }
        if (ended || (t->master < 0 && t->pid <= 0)) { int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status); if (ended) { t->pid = -1; printf("[64] AURORA PTY CLOSED status=%d\n", code); fflush(stdout); } if (code && app_ms() - t->born < 1500 && !t->ended) { t->ended = true; char text[96]; snprintf(text, sizeof(text), "\r\n\033[31mThe shell ended with status %d.\033[0m\r\n", code); vt_feed(t->vt, (const uint8_t*)text, strlen(text)); changed = true; } else if (!t->ended) { tab_close(i--); changed = true; continue; } }
    }
    struct tab* t = T(); if (t && was != app_focused()) { was = app_focused(); if (t->vt->focus) send(t, was ? "\033[I" : "\033[O", 3); }
    if (begin - looked > 700) { looked = begin; static char last[300]; char label[256], dir[PATH_MAX] = "", all[300]; if (t) { label_of(t, label, sizeof(label)); folder_of(t, dir, sizeof(dir)); snprintf(all, sizeof(all), "%.140s %.140s", label, dir); if (strcmp(all, last)) { strcpy(last, all); changed = true; char title[200]; snprintf(title, sizeof(title), "Terminal - %.180s", label); app_title(title); } } }
    return changed;
}
static void cleanup(void) { while (tab_count) tab_free(tabs[--tab_count]); free(waiting); if (events >= 0) close(events); }
int terminal_app_open(const char* name, const char* argument) {
    static const struct app_hooks hooks = {.key = key, .context = context, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 100, .close = closing, .cleanup = cleanup}; char command[PATH_MAX * 2] = ""; const char* note = NULL; snprintf(start_dir, sizeof(start_dir), "%s", file_home());
    if (!strcmp(name, "runfile")) {
        struct stat st; if (!argument || lstat(argument, &st) || !S_ISREG(st.st_mode)) return -1; enum file_type kind = file_type_of(argument, &st); if ((kind != FILE_NATIVE && kind != FILE_APPIMAGE) || access(argument, X_OK) || launch_command(command, sizeof(command), argument, kind)) return -1;
        snprintf(start_dir, sizeof(start_dir), "%s", argument); char* p = strrchr(start_dir, '/'); if (!p) return -1; p[p == start_dir ? 1 : 0] = 0; note = kind == FILE_APPIMAGE ? "Enter unpacks and runs this AppImage" : "Enter runs this program";
    } else if (argument) snprintf(start_dir, sizeof(start_dir), "%s", argument);
    signal(SIGPIPE, SIG_IGN); int id = window_create("Terminal", 0, 0, 110, 36, draw, NULL); if (id < 0) return id; config(false); app_size(880, 560, 320, 200); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); events = epoll_create1(EPOLL_CLOEXEC); app_watch(events); tab_open(start_dir, command[0] ? command : NULL); if (note) ui_toast(note); return id;
}
