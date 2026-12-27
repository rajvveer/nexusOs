/* Preview (aurora-app preview FILE): a PDF document, all pages one below the other, with small pictures of them at the
 * left. Debian's poppler-utils do the work: pdfinfo tells the page sizes, pdftoppm draws one page at exactly the pixels
 * it is shown with. One thread runs them, always for what is on screen first; pages far from the view are forgotten.
 * Each program has a time limit, and its output a size limit: a document is somebody else's data.
 * Keys: arrows, Page Up/Down, Space, Home, End; Ctrl+plus / minus / 0 or Ctrl+wheel zoom, W fits the width, P the page;
 * R (Shift+R) turns, T shows the small pages, F full screen, Ctrl+C copies the page's text, Ctrl+P prints.
 * "[64] AURORA PREVIEW ..." lines on stdout: tests/test_aurora_preview.py. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_ui.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"
extern void aurora_child_disconnect(void);

enum { ZOOM_IN = 1, ZOOM_OUT, ZOOM_TEXT, TURN, MORE, SIDEBAR, STAGE, THUMB, BAR, SIDE_BAR, GET, BROWSER };
enum { M_COPY = 1, M_PRINT, M_FOLDER, M_BROWSER, M_WIDTH, M_PAGE, M_REAL, M_FULL };
#define MAX_PAGES 5000
#define GAP 14
#define SIDE_W 168
#define THUMB_W 104
struct shot { uint32_t* px; int w, h, turn; };                 /* px NULL: not drawn yet */
struct sheet { double w, h; struct shot page, thumb; bool bad; }; /* points (1/72 inch), as the document shows the page */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t wanted = PTHREAD_COND_INITIALIZER; static pthread_t worker; static bool quit;
static struct sheet* sheets; static int pages; static char path[PATH_MAX], problem[200]; static bool loading; static int wake[2] = {-1, -1};
static struct { int page, w, h, turn; bool thumb; } want[64]; static int wants;            /* in the order to draw them */
static int win_w, win_h, stage_x, stage_w, top_y, current, turned, fit = 1; static double zoom = 1; static bool side = true;   /* fit: 0 zoom, 1 width, 2 page */
static struct ui_scroll scroll, thumbs; static double pan_x; static int keep_page = -1; static double keep_part;

/* ---- the programs ---- */
static double now_s(void) { return (double)app_ms() / 1000; }
/* Runs argv and returns what it writes (malloc'd, a zero byte after it), NULL when it fails, takes longer than seconds or writes more than most. */
static char* output_of(char* const argv[], size_t most, double seconds, size_t* size) {
    int p[2]; if (pipe2(p, O_CLOEXEC)) return NULL;
    pid_t pid = fork(); if (pid < 0) { close(p[0]); close(p[1]); return NULL; }
    if (!pid) { int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 0); dup2(null, 2); } dup2(p[1], 1); aurora_child_disconnect(); execv(argv[0], argv); _exit(127); }
    close(p[1]); char* data = NULL; size_t used = 0, room = 0; double end = now_s() + seconds; bool good = false;
    for (;;) {
        double left = end - now_s(); struct pollfd f = {p[0], POLLIN, 0}; pthread_mutex_lock(&lock); bool stop = quit; pthread_mutex_unlock(&lock); if (left <= 0 || stop) break;
        int ready = poll(&f, 1, left > .2 ? 200 : (int)(left * 1000) + 1); if (ready <= 0) continue;
        if (room - used < 65536) { size_t more = room ? room * 2 : 1 << 18; if (more > most + 65537) more = most + 65537; char* grown = more > used + 1 ? realloc(data, more) : NULL; if (!grown) break; data = grown; room = more; }
        ssize_t n = read(p[0], data + used, room - used - 1); if (n < 0 && errno == EINTR) continue; if (n <= 0) { good = !n; break; } used += (size_t)n; if (used > most) break;
    }
    close(p[0]); if (!good) kill(pid, SIGKILL); int status = -1; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!good || !WIFEXITED(status) || WEXITSTATUS(status) || !data) { free(data); return NULL; }
    data[used] = 0; *size = used; return data;
}
static void turn_picture(struct shot* s, int quarter) {        /* clockwise */
    for (; quarter > 0; quarter--) { uint32_t* t = malloc((size_t)s->w * s->h * 4); if (!t) return; for (int y = 0; y < s->h; y++) for (int x = 0; x < s->w; x++) t[(size_t)x * s->h + s->h - 1 - y] = s->px[(size_t)y * s->w + x]; free(s->px); s->px = t; int w = s->w; s->w = s->h; s->h = w; }
}
static bool draw_page(int page, int w, int h, int turn, struct shot* out) {     /* w x h: as shown, after turning */
    char number[16], sw[16], sh[16]; snprintf(number, sizeof(number), "%d", page + 1); snprintf(sw, sizeof(sw), "%d", turn & 1 ? h : w); snprintf(sh, sizeof(sh), "%d", turn & 1 ? w : h);
    char* argv[] = {"/usr/bin/pdftoppm", "-f", number, "-l", number, "-scale-to-x", sw, "-scale-to-y", sh, path, NULL}; size_t size = 0; char* data = output_of(argv, (size_t)w * h * 3 + 4096, 30, &size); if (!data) return false;
    int iw = 0, ih = 0, depth = 0, used = 0; bool good = sscanf(data, "P6 %d %d %d%n", &iw, &ih, &depth, &used) == 3 && depth == 255 && iw > 0 && ih > 0 && iw <= 16384 && ih <= 16384 && (size_t)used + 1 + (size_t)iw * ih * 3 <= size;
    uint32_t* px = good ? malloc((size_t)iw * ih * 4) : NULL; if (px) { const unsigned char* in = (const unsigned char*)data + used + 1; for (size_t i = 0, n = (size_t)iw * ih; i < n; i++, in += 3) px[i] = 0xFF000000u | (uint32_t)in[0] << 16 | (uint32_t)in[1] << 8 | in[2]; }
    free(data); if (!px) return false; *out = (struct shot){px, iw, ih, turn}; turn_picture(out, turn); return true;
}
static void read_document(void) {
    char* argv[] = {"/usr/bin/pdfinfo", "-f", "1", "-l", "5000", path, NULL}; size_t size; char* data = output_of(argv, 4 << 20, 30, &size); char why[200] = "The file is damaged, protected by a password or not a PDF."; struct sheet* list = NULL; int count = 0;
    if (data) {
        char* at = strstr(data, "Pages:"); count = at ? atoi(at + 6) : 0; if (count > MAX_PAGES) count = MAX_PAGES; list = count > 0 ? calloc((size_t)count, sizeof(*list)) : NULL;
        for (int i = 0; list && i < count; i++) { list[i].w = 612; list[i].h = 792; }
        for (char *save, *line = list ? strtok_r(data, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) { int n, rot; double w, h;
            if (sscanf(line, "Page %d size: %lf x %lf", &n, &w, &h) == 3 && n > 0 && n <= count && w >= 1 && h >= 1 && w < 20000 && h < 20000) { list[n - 1].w = w; list[n - 1].h = h; }
            else if (sscanf(line, "Page %d rot: %d", &n, &rot) == 2 && n > 0 && n <= count && rot % 180) { double t = list[n - 1].w; list[n - 1].w = list[n - 1].h; list[n - 1].h = t; } }
        if (!count) snprintf(why, sizeof(why), "The document has no pages.");
        free(data);
    }
    pthread_mutex_lock(&lock); sheets = list; pages = list ? count : 0; loading = false; if (!list) snprintf(problem, sizeof(problem), "%s", why); pthread_mutex_unlock(&lock);
    if (list) printf("[64] AURORA PREVIEW OPEN path=%s format=PDF size=%.0fx%.0f pages=%d\n", path, list[0].w, list[0].h, count); else printf("[64] AURORA PREVIEW ERROR path=%s why=%s\n", path, why);
    fflush(stdout);
}
static void poke(void) { char c = 1; if (wake[1] >= 0 && write(wake[1], &c, 1) < 0) {} }
static void* work(void* arg) {
    (void)arg; read_document(); poke(); pthread_mutex_lock(&lock);
    while (!quit) {
        if (!wants) { pthread_cond_wait(&wanted, &lock); continue; }
        int page = want[0].page, w = want[0].w, h = want[0].h, turn = want[0].turn; bool thumb = want[0].thumb; wants--; memmove(want, want + 1, (size_t)wants * sizeof(*want)); pthread_mutex_unlock(&lock);
        struct shot s; double t = now_s(); bool good = draw_page(page, w, h, turn, &s); pthread_mutex_lock(&lock); struct shot* to = thumb ? &sheets[page].thumb : &sheets[page].page;
        if (good) { free(to->px); *to = s; if (!thumb) { printf("[64] AURORA PREVIEW PAGE %d of %d rendered=%dx%d ms=%d\n", page + 1, pages, s.w, s.h, (int)((now_s() - t) * 1000)); fflush(stdout); } } else sheets[page].bad = true;
        pthread_mutex_unlock(&lock); poke(); pthread_mutex_lock(&lock);
    }
    pthread_mutex_unlock(&lock); return NULL;
}

/* ---- geometry: sizes in logical window pixels ---- */
static double wide_of(int i) { return (turned & 1 ? sheets[i].h : sheets[i].w) * 96 / 72; }
static double tall_of(int i) { return (turned & 1 ? sheets[i].w : sheets[i].h) * 96 / 72; }
static double scale_now(void) {
    if (!pages) return 1;
    int i = current < pages ? current : 0; double w = wide_of(i), h = tall_of(i), z = fit == 1 ? (stage_w - 56) / w : fit == 2 ? fmin((stage_w - 40) / w, (win_h - top_y - 2 * GAP) / h) : zoom; if (fit == 1 && z > 1.5) z = 1.5; return z < .1 ? .1 : z > 5 ? 5 : z;
}
static double page_top(int page, double z) { double y = GAP; for (int i = 0; i < page && i < pages; i++) y += floor(tall_of(i) * z) + GAP; return y; }
static void hold(void) { double z = scale_now(); keep_page = current; keep_part = pages ? (scroll.pos + (win_h - top_y) / 3.0 - page_top(current, z)) / (tall_of(current) * z) : 0; }   /* what is on show stays there when the size changes */
static void set_zoom(double z, int mode) { hold(); fit = mode; if (!mode) zoom = z < .25 ? .25 : z > 5 ? 5 : z; printf("[64] AURORA PREVIEW ZOOM percent=%d\n", (int)(scale_now() * 100 + .5)); fflush(stdout); }
static void go(int page) { if (!pages) return; page = page < 0 ? 0 : page >= pages ? pages - 1 : page; current = page; scroll.target = page_top(page, scale_now()) - GAP; if (fabs(scroll.target - scroll.pos) > win_h * 2.0) scroll.pos = scroll.target; }

/* ---- drawing ---- */
static void ask_for(int page, int w, int h, bool thumb) { if (wants < (int)(sizeof(want) / sizeof(*want)) && !sheets[page].bad) { want[wants].page = page; want[wants].w = w; want[wants].h = h; want[wants].turn = turned; want[wants++].thumb = thumb; } }
static void draw_stage(void) {
    double z = scale_now(); int vh = win_h - top_y, dpi = ui_phys_scale(); double total = page_top(pages, z); if (keep_page >= 0) { scroll.pos = scroll.target = page_top(keep_page, z) + keep_part * tall_of(keep_page) * z - vh / 3.0; keep_page = -1; }
    ui_scroll_range(&scroll, vh, (int)total); ui_clip(stage_x, top_y, stage_w, vh); double y = GAP - scroll.pos, widest = 0; int centre = -1, first = -1, last = -1;
    for (int i = 0; i < pages; i++) {
        int w = (int)(wide_of(i) * z), h = (int)floor(tall_of(i) * z), top = top_y + (int)floor(y); y += h + GAP; if (top + h < top_y) continue; if (top > win_h) break;
        if (w > widest) widest = w; if (first < 0) first = i; last = i; if (centre < 0 && top + h > top_y + vh / 3) centre = i;
        double most = w > stage_w - 24 ? (w - stage_w) / 2.0 + 20 : 0, shift = pan_x > most ? most : pan_x < -most ? -most : pan_x; int x = stage_x + (int)((stage_w - w) / 2.0 - shift);
        ui_tint(x - 1, top + 2, w + 2, h + 1, 3, 0, 70); ui_fill(x, top, w, h, 0xFFFFFF); struct shot* s = &sheets[i].page; int pw = (w * dpi + 60) / 120, ph = (h * dpi + 60) / 120;
        double k = sqrt(24e6 / ((double)pw * ph)); if (k < 1) { pw = (int)(pw * k); ph = (int)(ph * k); }
        if (s->px && s->turn == turned) ui_image(x, top, w, h, s->px, s->w, s->h, s->w, false); else if (sheets[i].thumb.px && sheets[i].thumb.turn == turned) ui_image(x, top, w, h, sheets[i].thumb.px, sheets[i].thumb.w, sheets[i].thumb.h, sheets[i].thumb.w, false);
        else if (sheets[i].bad) ui_txt_fit_c(x + w / 2, top + h / 2, w - 20, "This page cannot be shown", 13, 0, 0x70737C);
        if (!s->px || s->turn != turned || abs(s->w - pw) > 1) ask_for(i, pw, ph, false);
    }
    ui_unclip(); if (centre >= 0 && centre != current) { current = centre; int th = 0; for (int i = 0; i < centre; i++) th += (int)(THUMB_W * tall_of(i) / wide_of(i)) + 34; ui_scroll_show(&thumbs, th, th + 170); }
    for (int i = last + 1; first >= 0 && i <= last + 1 && i < pages; i++) { int w = (int)(wide_of(i) * z), h = (int)floor(tall_of(i) * z); struct shot* s = &sheets[i].page; int pw = (w * dpi + 60) / 120, ph = (h * dpi + 60) / 120; if ((double)pw * ph < 24e6 && (!s->px || s->turn != turned || abs(s->w - pw) > 1)) ask_for(i, pw, ph, false); }   /* the next one, ahead */
    for (int i = 0; i < pages; i++) if ((i < first - 3 || i > last + 3) && sheets[i].page.px) { free(sheets[i].page.px); sheets[i].page.px = NULL; }
    double most = widest > stage_w - 24 ? (widest - stage_w) / 2.0 + 20 : 0; if (pan_x > most) pan_x = most; if (pan_x < -most) pan_x = -most; ui_scrollbar(UI_ID(BAR, 0), stage_x + stage_w - 9, top_y, vh, &scroll);
}
static void draw_side(void) {
    int top = UI_HEADER, vh = win_h - top, total = 8, dpi = ui_phys_scale(); ui_fill(0, 0, SIDE_W, win_h, UI_SIDE); ui_vhair(SIDE_W, 0, win_h); for (int i = 0; i < pages; i++) total += (int)(THUMB_W * tall_of(i) / wide_of(i)) + 34;
    ui_scroll_range(&thumbs, vh, total); ui_clip(0, top, SIDE_W, vh); int y = top + 8 - (int)thumbs.pos, x = (SIDE_W - THUMB_W) / 2; char number[16];
    for (int i = 0; i < pages; i++) {
        int h = (int)(THUMB_W * tall_of(i) / wide_of(i)), at = y; y += h + 34; if (at + h + 34 < top) continue; if (at > win_h) break;
        snprintf(number, sizeof(number), "Page %d", i + 1); ui_hot(UI_ID(THUMB, i), x - 8, at, THUMB_W + 16, h + 30); ui_note_button(x - 8, at, THUMB_W + 16, h + 30, number); if (i == current) ui_box(x - 8, at, THUMB_W + 16, h + 30, 8, UI_CARD2); else if (ui_over(UI_ID(THUMB, i))) ui_box(x - 8, at, THUMB_W + 16, h + 30, 8, UI_CARD);
        ui_fill(x, at + 8, THUMB_W, h, 0xFFFFFF); struct shot* s = &sheets[i].thumb; if (s->px && s->turn == turned) ui_image(x, at + 8, THUMB_W, h, s->px, s->w, s->h, s->w, false); else ask_for(i, THUMB_W * dpi / 120, h * dpi / 120 > 0 ? h * dpi / 120 : 1, true);
        snprintf(number, sizeof(number), "%d", i + 1); ui_txt_c(SIDE_W / 2, at + h + 19, number, 11, i == current, i == current ? UI_TEXT : UI_FAINT);
    }
    ui_unclip(); ui_scrollbar(UI_ID(SIDE_BAR, 0), SIDE_W - 9, top, vh, &thumbs);
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); bool full = app_fullscreen(); pthread_mutex_lock(&lock); wants = 0;
    bool list = side && !full && pages > 1 && win_w > 560; stage_x = list ? SIDE_W + 1 : 0; stage_w = win_w - stage_x; top_y = full ? 0 : UI_HEADER; ui_fill(stage_x, top_y, stage_w, win_h - top_y, full ? 0 : 0x131417);
    ui_hot(UI_ID(STAGE, 0), stage_x, top_y, stage_w, win_h - top_y); const char* name = path[0] ? strrchr(path, '/') + 1 : "Preview"; int cx = stage_x + stage_w / 2, cy = win_h / 2;
    if (!path[0]) ui_empty(cx, cy - 20, G_TEXT, "No document", "Open a PDF from Files, or drop its name here with aurora-app preview FILE.");
    else if (!preview_ready()) {
        ui_empty(cx, cy - 60, G_TEXT, "One more piece is needed", "Documents are drawn with Poppler, which is not on this computer yet."); int w = ui_button_w("Get Poppler", G_DOWNLOAD), v = ui_button_w("Open in browser", G_GLOBE); ui_button(UI_ID(GET, 0), cx - (w + v + 10) / 2, cy + 30, w, 32, "Get Poppler", G_DOWNLOAD, UI_PRIMARY); ui_button(UI_ID(BROWSER, 0), cx - (w + v + 10) / 2 + w + 10, cy + 30, v, 32, "Open in browser", G_GLOBE, 0);
    } else if (problem[0]) { ui_empty(cx, cy - 60, G_WARN, "This document cannot be shown", problem); int v = ui_button_w("Open in browser", G_GLOBE); ui_button(UI_ID(BROWSER, 0), cx - v / 2, cy + 30, v, 32, "Open in browser", G_GLOBE, 0); }
    else if (loading) ui_txt_c(cx, cy, "Opening...", 13, 0, UI_FAINT); else if (pages) { draw_stage(); if (list) draw_side(); }
    int count = pages, at = current; pthread_mutex_unlock(&lock); if (wants) pthread_cond_signal(&wanted); if (full) return;
    ui_fill(stage_x, 0, stage_w, UI_HEADER, UI_BG); ui_hair(stage_x, UI_HEADER - 1, stage_w); int right = win_w - 10, left = (list ? SIDE_W : UI_LIGHTS) + 8; char text[64];
    if (count) {
        ui_icon_button(UI_ID(MORE, 0), right - 32, 10, 32, G_MORE, 0, "More"); right -= 36; ui_icon_button(UI_ID(TURN, 0), right - 32, 10, 32, G_ROTATE, 0, "Turn right (R)"); right -= 44;
        ui_icon_button(UI_ID(ZOOM_IN, 0), right - 32, 10, 32, G_ZOOM_IN, 0, "Larger (Ctrl +)"); right -= 32; snprintf(text, sizeof(text), "%d %%", (int)(scale_now() * 100 + .5)); ui_button(UI_ID(ZOOM_TEXT, 0), right - 58, 12, 58, 28, text, G_NONE, UI_GHOST); ui_tip(fit == 1 ? "Whole page (P)" : "Page width (W)"); right -= 58; ui_icon_button(UI_ID(ZOOM_OUT, 0), right - 32, 10, 32, G_ZOOM_OUT, 0, "Smaller (Ctrl -)"); right -= 40;
        if (count > 1 && win_w > 560) { ui_icon_button(UI_ID(SIDEBAR, 0), left, 10, 32, G_SIDEBAR, side ? UI_ON : 0, "Small pages (T)"); left += 42; }
        snprintf(text, sizeof(text), "Page %d of %d", at + 1, count); if (right - left > 70) { ui_txt_fit(left, 18, right - left, name, 14, 1, UI_TEXT); ui_txt_fit(left, 36, right - left, text, 12, 0, UI_FAINT); }
    } else ui_txt_fit(left, 26, right - left, name, 15, 1, UI_TEXT);
}

/* ---- actions ---- */
static void full_screen(void) { hold(); app_set_fullscreen(!app_fullscreen()); }
static void turn(int by) { hold(); turned = (turned + by + 4) % 4; printf("[64] AURORA PREVIEW ROTATED angle=%d\n", turned * 90); fflush(stdout); }
static void copy_text(void) {
    char number[16]; snprintf(number, sizeof(number), "%d", current + 1); char* argv[] = {"/usr/bin/pdftotext", "-f", number, "-l", number, "-layout", path, "-", NULL}; size_t size = 0; char* text = output_of(argv, 4 << 20, 10, &size); size_t n = 0; for (size_t i = 0; text && i < size; i++) if (text[i] != '\f') text[n++] = text[i];
    while (n && strchr(" \n\r\t", text[n - 1])) n--; if (!n) ui_toast("This page has no text, only pictures"); else { app_copy(text, n); ui_toastf("Text of page %d copied", current + 1); } printf("[64] AURORA PREVIEW COPIED bytes=%zu\n", n); fflush(stdout); free(text);
}
static void print_it(void) {
    if (access("/usr/bin/lp", X_OK)) { ui_toast("Printing needs CUPS: install cups in Software"); printf("[64] AURORA PREVIEW PRINT unavailable\n"); fflush(stdout); return; }
    char* argv[] = {"/usr/bin/lp", path, NULL}; size_t size; char* out = output_of(argv, 4096, 20, &size); if (out) out[strcspn(out, "\n")] = 0; ui_toastf(out ? "Sent to the printer" : "The printer did not take the document"); printf("[64] AURORA PREVIEW PRINT ok=%d %s\n", out != NULL, out ? out : ""); fflush(stdout); free(out);
}
static void pick(int id) {
    switch (id) {
    case M_COPY: copy_text(); break; case M_PRINT: print_it(); break; case M_FOLDER: app_start_aurora("files", path); break; case M_BROWSER: if (!app_start_browser(path)) ui_toast("No web browser is installed"); break;
    case M_WIDTH: set_zoom(0, 1); break; case M_PAGE: set_zoom(0, 2); break; case M_REAL: set_zoom(1, 0); break; case M_FULL: full_screen(); break; default: break;
    }
}
static void menu(int x, int y) {
    static const struct ui_item items[] = {{M_WIDTH, "Page width", G_NONE, 0, "W"}, {M_PAGE, "Whole page", G_FIT, 0, "P"}, {M_REAL, "100 %", G_NONE, 0, "Ctrl+0"}, {M_FULL, "Full screen", G_FULLSCREEN, 0, "F"}, {0, NULL, 0, 0, NULL},
        {M_COPY, "Copy the text of this page", G_COPY, 0, "Ctrl+C"}, {M_PRINT, "Print...", G_FILE, 0, "Ctrl+P"}, {0, NULL, 0, 0, NULL}, {M_FOLDER, "Show in Files", G_FOLDER, 0, NULL}, {M_BROWSER, "Open in the browser", G_GLOBE, 0, NULL}};
    if (pages) ui_menu(x, y, items, 10, pick);
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y);
    switch (UI_KIND(hit)) {
    case ZOOM_IN: set_zoom(scale_now() * 1.25, 0); break; case ZOOM_OUT: set_zoom(scale_now() / 1.25, 0); break; case ZOOM_TEXT: set_zoom(0, fit == 1 ? 2 : 1); break; case TURN: turn(1); break; case MORE: menu(win_w - 40, UI_HEADER - 6); break;
    case SIDEBAR: hold(); side = !side; break; case THUMB: go(UI_INDEX(hit)); break; case STAGE: if (app_clicks() == 2) full_screen(); break;
    case GET: if (!app_start_aurora("software", "poppler-utils")) ui_toast("Software does not start"); break; case BROWSER: pick(M_BROWSER); break; default: break;
    }
}
static void drag(int x, int y, int phase) {
    static int what, lx, ly; if (!phase) { what = UI_KIND(ui_at(x, y)); lx = x; ly = y; }
    if (what == BAR) ui_scroll_drag(&scroll, y, top_y, win_h - top_y, phase); else if (what == SIDE_BAR) ui_scroll_drag(&thumbs, y, UI_HEADER, win_h - UI_HEADER, phase); else if (what == STAGE && phase == 1) { pan_x -= x - lx; scroll.pos = scroll.target = scroll.pos - (y - ly); lx = x; ly = y; }
}
static void context(int x, int y) { if (UI_KIND(ui_at(x, y)) == STAGE) menu(x, y); }
static void wheel(int x, int y, int dx, int dy) { (void)y; if (x < stage_x) ui_scroll_by(&thumbs, dy); else if (app_mods() & APP_CTRL) set_zoom(scale_now() * exp(-dy / 350.0), 0); else { ui_scroll_by(&scroll, dy); pan_x += dx; } }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)utf8; uint32_t low = sym >= XKB_KEY_A && sym <= XKB_KEY_Z ? sym + 32 : sym; int view = win_h - top_y; if (!pages || mods & (APP_ALT | APP_SUPER)) return false;
    if (mods & APP_CTRL) switch (low) { case XKB_KEY_plus: case XKB_KEY_equal: case XKB_KEY_KP_Add: set_zoom(scale_now() * 1.25, 0); return true; case XKB_KEY_minus: case XKB_KEY_KP_Subtract: set_zoom(scale_now() / 1.25, 0); return true; case XKB_KEY_0: case XKB_KEY_KP_0: set_zoom(1, 0); return true; case XKB_KEY_c: copy_text(); return true; case XKB_KEY_p: print_it(); return true; default: return false; }
    switch (low) {
    case XKB_KEY_Up: ui_scroll_by(&scroll, -70); return true; case XKB_KEY_Down: ui_scroll_by(&scroll, 70); return true; case XKB_KEY_space: ui_scroll_by(&scroll, mods & APP_SHIFT ? 60 - view : view - 60); return true;
    case XKB_KEY_Page_Up: case XKB_KEY_Left: go(current - 1); return true; case XKB_KEY_Page_Down: case XKB_KEY_Right: go(current + 1); return true; case XKB_KEY_Home: go(0); return true; case XKB_KEY_End: go(pages - 1); return true;
    case XKB_KEY_plus: case XKB_KEY_equal: set_zoom(scale_now() * 1.25, 0); return true; case XKB_KEY_minus: set_zoom(scale_now() / 1.25, 0); return true; case XKB_KEY_0: set_zoom(0, 1); return true; case XKB_KEY_w: set_zoom(0, 1); return true; case XKB_KEY_p: set_zoom(0, 2); return true;
    case XKB_KEY_r: turn(mods & APP_SHIFT ? -1 : 1); return true; case XKB_KEY_t: hold(); side = !side; return true; case XKB_KEY_f: case XKB_KEY_F11: full_screen(); return true; case XKB_KEY_Escape: if (!app_fullscreen()) return false; full_screen(); return true; default: return false;
    }
}
static bool tick(void) { char poked[64]; bool changed = false; while (wake[0] >= 0 && read(wake[0], poked, sizeof(poked)) > 0) changed = true; return changed; }
static void cleanup(void) { if (!worker) return; pthread_mutex_lock(&lock); quit = true; pthread_cond_signal(&wanted); pthread_mutex_unlock(&lock); pthread_join(worker, NULL); }
bool preview_ready(void) { return !access("/usr/bin/pdftoppm", X_OK) && !access("/usr/bin/pdfinfo", X_OK); }
int preview_app_open(const char* argument) {
    static const struct app_hooks hooks = {.key = key, .context = context, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 1000, .cleanup = cleanup}; int id = window_create("Preview", 0, 0, 110, 44, draw, NULL); if (id < 0) return id;
    app_size(900, 760, 420, 320); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); struct stat st;
    if (argument && (!realpath(argument, path) || stat(path, &st) || !S_ISREG(st.st_mode))) { int e = stat(argument, &st) ? errno : S_ISDIR(st.st_mode) ? EISDIR : EINVAL; snprintf(path, sizeof(path), "%s%s", strchr(argument, '/') ? "" : "./", argument); snprintf(problem, sizeof(problem), "%s", strerror(e ? e : EINVAL)); printf("[64] AURORA PREVIEW ERROR path=%s why=%s\n", path, problem); fflush(stdout); return id; }
    if (!argument) return id;
    char title[200]; snprintf(title, sizeof(title), "%.150s - Preview", strrchr(path, '/') + 1); app_title(title);
    if (!preview_ready()) { printf("[64] AURORA PREVIEW ERROR path=%s why=poppler-utils is not installed\n", path); fflush(stdout); return id; }
    if (!pipe2(wake, O_CLOEXEC | O_NONBLOCK)) app_watch(wake[0]); loading = true; if (pthread_create(&worker, NULL, work, NULL)) { worker = 0; loading = false; snprintf(problem, sizeof(problem), "Not enough memory"); }
    return id;
}
