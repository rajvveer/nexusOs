/* Preview (aurora-app preview FILE...): pictures and PDF documents (aurora_image.h).
 * Left/Right (or the toolbar arrows, PgUp/PgDn) go through the pages of a PDF, then the other files; + and - zoom
 * (25..800 %), 0 fits the window; R rotates clockwise (Shift+R the other way); dragging or Up/Down moves a zoomed page;
 * Ctrl+E exports a picture as a one-page PDF next to it; Ctrl+P prints through CUPS (lp, to its PDF printer when there is
 * one) where installed. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "aurora_apps2.h"
#include "aurora_extra.h"
#include "aurora_image.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

#define FILES 64
#define TOOLBAR 44
static char* files[FILES]; static int file_count, file_index;
static struct aurora_image picture; static bool is_pdf, loaded; static int pages = 1, page = 1, rotation; static double page_w = 612, page_h = 792;
static int zoom;   /* percent of the picture's pixels; 0 = fit */
static int pan_x, pan_y, drag_x, drag_y, view_w = 800, view_h = 600, rendered_dpi;
static char status_text[300];

static void say_error(const char* why) { snprintf(status_text, sizeof(status_text), "%s", why); printf("[64] AURORA PREVIEW ERROR path=%s why=%s\n", file_count ? files[file_index] : "-", why); fflush(stdout); }
static int fit_percent(void) {
    if (!picture.w || !picture.h) return 100;
    int a = (int)((long long)(view_w - 20) * 100 / picture.w), b = (int)((long long)(view_h - 20) * 100 / picture.h); int p = a < b ? a : b;
    return p < 1 ? 1 : p > 100 && !is_pdf ? 100 : p;
}
static void render_pdf_page(void) {
    char why[200]; int dpi = 96;
    if (page_w > 0 && page_h > 0) {   /* fit the page in the window at 100 %, more when zoomed (at most 300 dpi and 4096 pixels) */
        double fit = (view_w - 20) / (page_w / 72.0); double fh = (view_h - 20) / (page_h / 72.0); if (fh < fit) fit = fh;
        dpi = (int)(fit * (zoom ? zoom / 100.0 : 1.0)); if (dpi < 24) dpi = 24; if (dpi > 300) dpi = 300;
        while (dpi > 24 && (page_w / 72.0 * dpi > 4096 || page_h / 72.0 * dpi > 4096)) dpi -= 8;
    }
    aurora_image_free(&picture);
    if (!aurora_pdf_render(files[file_index], page, dpi, &picture, why, sizeof(why))) { say_error(why); loaded = false; return; }
    for (int r = 0; r < rotation / 90; r++) aurora_image_rotate(&picture, true);
    loaded = true; rendered_dpi = dpi;
    printf("[64] AURORA PREVIEW PAGE %d of %d rendered=%dx%d dpi=%d\n", page, pages, picture.w, picture.h, dpi); fflush(stdout);
}
static void load_current(void) {
    aurora_image_free(&picture); loaded = false; pan_x = pan_y = 0; zoom = 0; rotation = 0; page = 1; pages = 1; is_pdf = false;
    if (!file_count) return;
    const char* path = files[file_index]; char why[200] = "";
    const char* base = strrchr(path, '/'); char t[300]; snprintf(t, sizeof(t), "%s - Preview", base ? base + 1 : path); aurora_app_set_title(t);
    if (aurora_image_is_pdf(path)) {
        is_pdf = true;
        if (!aurora_pdf_info(path, &pages, &page_w, &page_h, why, sizeof(why))) { say_error(why); return; }
        render_pdf_page(); if (!loaded) return;
        printf("[64] AURORA PREVIEW OPEN path=%s format=PDF size=%dx%d pages=%d\n", path, picture.w, picture.h, pages);
    } else {
        if (!aurora_image_load(path, &picture, why, sizeof(why))) { say_error(why); return; }
        loaded = true; printf("[64] AURORA PREVIEW OPEN path=%s format=%s size=%dx%d pages=1\n", path, picture.format, picture.w, picture.h);
    }
    fflush(stdout);
    snprintf(status_text, sizeof(status_text), "%s %dx%d%s", picture.format, picture.w, picture.h, file_count > 1 ? "  -  Left/Right: other files" : "");
}
static void go(int step) {
    if (is_pdf && page + step >= 1 && page + step <= pages) { page += step; pan_x = pan_y = 0; render_pdf_page(); return; }
    if (file_count > 1) { file_index = (file_index + step + file_count) % file_count; load_current(); }
}
static void set_zoom(int percent) {
    if (percent && percent < 25) percent = 25; if (percent > 800) percent = 800; zoom = percent;
    if (is_pdf) render_pdf_page();
    printf("[64] AURORA PREVIEW ZOOM percent=%d\n", zoom ? zoom : fit_percent()); fflush(stdout);
}
static void rotate(bool clockwise) {
    if (!loaded) return; aurora_image_rotate(&picture, clockwise); rotation = (rotation + (clockwise ? 90 : 270)) % 360;
    printf("[64] AURORA PREVIEW ROTATED angle=%d size=%dx%d\n", rotation, picture.w, picture.h); fflush(stdout);
}
static bool unused_name(const char* path, const char* ext, char* out, size_t size) {
    char stem[PATH_MAX]; snprintf(stem, sizeof(stem), "%s", path); char* dot = strrchr(stem, '.'); char* slash = strrchr(stem, '/'); if (dot && (!slash || dot > slash)) *dot = 0;
    for (int n = 1; n < 100; n++) { if (n == 1) snprintf(out, size, "%s%s", stem, ext); else snprintf(out, size, "%s %d%s", stem, n, ext); if (access(out, F_OK)) return true; }
    return false;
}
static void export_pdf(void) {
    if (!loaded) return; if (is_pdf) { snprintf(status_text, sizeof(status_text), "This document is a PDF already."); return; }
    char out[PATH_MAX]; if (!unused_name(files[file_index], ".pdf", out, sizeof(out)) || !aurora_image_save_pdf(&picture, out)) { say_error(strerror(errno)); return; }
    snprintf(status_text, sizeof(status_text), "Exported %.200s", out); printf("[64] AURORA PREVIEW EXPORTED path=%s\n", out); fflush(stdout);
}
static void print_document(void) {
    if (!loaded) return;
    if (access("/usr/bin/lp", X_OK)) { snprintf(status_text, sizeof(status_text), "Printing needs CUPS (lp); use Export as PDF (Ctrl+E)."); printf("[64] AURORA PREVIEW PRINT unavailable\n"); fflush(stdout); return; }
    char temp[PATH_MAX] = ""; const char* doc = files[file_index];
    if (!is_pdf) { snprintf(temp, sizeof(temp), "/tmp/aurora-print-%d.pdf", (int)getpid()); if (!aurora_image_save_pdf(&picture, temp)) { say_error("cannot prepare the page"); return; } doc = temp; }
    int p[2]; if (pipe(p)) return;
    pid_t pid = fork();
    if (!pid) { close(p[0]); dup2(p[1], 1); dup2(p[1], 2); aurora_child_disconnect();
        if (!access("/etc/cups/ppd/PDF.ppd", F_OK)) execl("/usr/bin/lp", "lp", "-d", "PDF", doc, (char*)NULL); else execl("/usr/bin/lp", "lp", doc, (char*)NULL); _exit(127); }
    close(p[1]); char out[256] = ""; ssize_t n = pid > 0 ? read(p[0], out, sizeof(out) - 1) : -1; if (n > 0) out[n] = 0; close(p[0]);
    int status = -1; if (pid > 0) waitpid(pid, &status, 0); if (temp[0]) unlink(temp);
    out[strcspn(out, "\n")] = 0; bool ok = pid > 0 && WIFEXITED(status) && !WEXITSTATUS(status);
    snprintf(status_text, sizeof(status_text), ok ? "Sent to the printer: %.200s" : "Printing failed: %.200s", out);
    printf("[64] AURORA PREVIEW PRINT ok=%d %s\n", ok, out); fflush(stdout);
}
static bool key_hook(uint32_t sym, uint32_t ch, unsigned mods) {
    bool ctrl = mods & AURORA_APP_CTRL;
    if (ctrl && (sym == XKB_KEY_e || sym == XKB_KEY_E)) { export_pdf(); return true; }
    if (ctrl && (sym == XKB_KEY_p || sym == XKB_KEY_P)) { print_document(); return true; }
    if (ctrl && (sym == XKB_KEY_w || sym == XKB_KEY_W)) { window_destroy(0); return true; }
    switch (sym) {
    case XKB_KEY_Left: case XKB_KEY_Page_Up: go(-1); return true;
    case XKB_KEY_Right: case XKB_KEY_Page_Down: case XKB_KEY_space: go(1); return true;
    case XKB_KEY_Up: pan_y -= 60; return true;
    case XKB_KEY_Down: pan_y += 60; return true;
    case XKB_KEY_Home: if (is_pdf && page != 1) { page = 1; render_pdf_page(); } return true;
    case XKB_KEY_End: if (is_pdf && page != pages) { page = pages; render_pdf_page(); } return true;
    case XKB_KEY_Escape: if (aurora_app_fullscreen()) aurora_app_set_fullscreen(false); else window_destroy(0); return true;
    }
    if (ch == '+' || ch == '=') { set_zoom((zoom ? zoom : fit_percent()) * 5 / 4 + 1); return true; }
    if (ch == '-') { set_zoom((zoom ? zoom : fit_percent()) * 4 / 5); return true; }
    if (ch == '0') { set_zoom(0); return true; }
    if (ch == 'r') { rotate(true); return true; }
    if (ch == 'R') { rotate(false); return true; }
    if (ch == 'f') { aurora_app_set_fullscreen(!aurora_app_fullscreen()); return true; }
    return false;
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int x, y, w, h; window_content_px(id, &x, &y, &w, &h);
    appui_px_fill(x, y, w, h, 0x141416);
    bool full = aurora_app_fullscreen(); int top = full ? 0 : TOOLBAR;
    if (!full) {
        appui_px_fill(x, y, w, TOOLBAR, APPUI_SIDEBAR); appui_px_sep(x, y + TOOLBAR - 1, w);
        appui_px_button(x + 10, y + 7, 36, 30, "<", false); appui_px_button(x + 50, y + 7, 36, 30, ">", false);
        appui_px_button(x + 100, y + 7, 36, 30, "-", false); appui_px_button(x + 140, y + 7, 36, 30, "+", false); appui_px_button(x + 180, y + 7, 50, 30, "Fit", false);
        appui_px_button(x + 240, y + 7, 70, 30, "Rotate", false); appui_px_button(x + 320, y + 7, 100, 30, "Export PDF", false); appui_px_button(x + 430, y + 7, 64, 30, "Print", false);
        char info[96]; if (is_pdf) snprintf(info, sizeof(info), "Page %d of %d  %d%%", page, pages, zoom ? zoom : 100); else snprintf(info, sizeof(info), "%d%%", zoom ? zoom : fit_percent());
        appui_px_text_r(x + w - 12, y + 14, info, APPUI_F_SMALL, APPUI_SUBTLE);
    }
    view_w = w; view_h = h - top - (full ? 0 : 24);
    if (!loaded) { appui_px_text_c(x + w / 2, y + top + view_h / 2 - 8, file_count ? status_text : "Open pictures or PDF documents from Files.", APPUI_F_BODY, APPUI_SUBTLE); return; }
    /* the picture at its scale, centred, clipped to the view: only the visible source rectangle is drawn */
    int percent = is_pdf ? (zoom ? 100 : 100) : (zoom ? zoom : fit_percent());
    if (is_pdf && !zoom) { int f = fit_percent(); if (f < 100) percent = f; }
    long dw = (long)picture.w * percent / 100, dh = (long)picture.h * percent / 100; if (dw < 1) dw = 1; if (dh < 1) dh = 1;
    long max_x = dw > view_w ? (dw - view_w) / 2 + 10 : 0, max_y = dh > view_h ? (dh - view_h) / 2 + 10 : 0;
    if (pan_x > max_x) pan_x = (int)max_x; if (pan_x < -max_x) pan_x = (int)-max_x; if (pan_y > max_y) pan_y = (int)max_y; if (pan_y < -max_y) pan_y = (int)-max_y;
    long left = x + (view_w - dw) / 2 - pan_x, topy = y + top + (view_h - dh) / 2 - pan_y;
    long vx0 = left < x ? x : left, vy0 = topy < y + top ? y + top : topy, vx1 = left + dw > x + view_w ? x + view_w : left + dw, vy1 = topy + dh > y + top + view_h ? y + top + view_h : topy + dh;
    if (vx1 > vx0 && vy1 > vy0) {
        int sx = (int)((vx0 - left) * 100 / percent), sy = (int)((vy0 - topy) * 100 / percent);
        int sw = (int)((vx1 - left) * 100 / percent) - sx, sh = (int)((vy1 - topy) * 100 / percent) - sy;
        if (sx + sw > picture.w) sw = picture.w - sx; if (sy + sh > picture.h) sh = picture.h - sy;
        if (sw > 0 && sh > 0) {
            if (picture.alpha) for (int cy = (int)vy0; cy < vy1; cy += 16) for (int cx = (int)vx0; cx < vx1; cx += 16)   /* transparency checkerboard */
                appui_px_fill(cx, cy, (int)(vx1 - cx < 16 ? vx1 - cx : 16), (int)(vy1 - cy < 16 ? vy1 - cy : 16), ((cx - vx0) / 16 + (cy - vy0) / 16) % 2 ? 0x505055 : 0x6a6a70);
            ui_image((int)vx0, (int)vy0, (int)(vx1 - vx0), (int)(vy1 - vy0), picture.px + (size_t)sy * picture.w + sx, sw, sh, picture.w, picture.alpha);
        }
    }
    if (!full) { appui_px_sep(x, y + h - 24, w); appui_px_text(x + 10, y + h - 20, status_text, APPUI_F_SMALL, APPUI_SUBTLE); }
}
static void click(int id, int px, int py) {
    (void)id; drag_x = px; drag_y = py;
    if (aurora_app_fullscreen() || py >= TOOLBAR || py < 7 || py >= 37) return;
    if (px >= 10 && px < 46) go(-1); else if (px >= 50 && px < 86) go(1);
    else if (px >= 100 && px < 136) set_zoom((zoom ? zoom : fit_percent()) * 4 / 5); else if (px >= 140 && px < 176) set_zoom((zoom ? zoom : fit_percent()) * 5 / 4 + 1);
    else if (px >= 180 && px < 230) set_zoom(0); else if (px >= 240 && px < 310) rotate(true); else if (px >= 320 && px < 420) export_pdf(); else if (px >= 430 && px < 494) print_document();
}
static void drag(int px, int py, int phase) {
    if (phase == 0) { drag_x = px; drag_y = py; return; }
    if (py < TOOLBAR && !aurora_app_fullscreen()) return;
    pan_x -= px - drag_x; pan_y -= py - drag_y; drag_x = px; drag_y = py;
}
static void scroll(int dir) { if (is_pdf && zoom == 0) go(dir > 0 ? 1 : -1); else pan_y += dir * 20; }
static void legacy_key(int id, char k) { (void)id; (void)k; }
int aurora_preview_open(int argc, char** argv) {
    for (int i = 0; i < argc && file_count < FILES; i++) { char real[PATH_MAX]; if (realpath(argv[i], real)) files[file_count++] = strdup(real); else { snprintf(status_text, sizeof(status_text), "%.100s: %s", argv[i], strerror(errno)); printf("[64] AURORA PREVIEW ERROR path=%s why=%s\n", argv[i], strerror(errno)); } }
    aurora_app_set_key_hook(key_hook); aurora_app_set_scroll(scroll); aurora_app_set_drag(drag);
    int id = window_create("Preview", 0, 0, 120, 44, draw, legacy_key); if (id < 0) return id;
    window_set_on_click(id, click);
    window_content_px(id, NULL, NULL, &view_w, &view_h); view_h -= TOOLBAR + 24;
    load_current();
    return id;
}
