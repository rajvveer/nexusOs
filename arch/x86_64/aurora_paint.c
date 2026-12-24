/* Paint: a pixel canvas with brush, eraser, shapes, fill, colour picker, text, undo and PNG files (gdk-pixbuf, loaded at run time). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_text.h"
#include "aurora_ui.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"

enum { TOOL = 1, COLOR, ACTION, SIZE, FILLED, PAPER };
enum { BRUSH, ERASER, LINE, RECT, ELLIPSE, BUCKET, PIPETTE, WORDS, TOOLS };
enum { A_UNDO, A_REDO, A_SAVE, A_MENU, A_NEW, A_OPEN, A_SAVE_AS, A_CLEAR, A_IN, A_OUT, A_FIT };
static const struct { int glyph; const char* tip; } TOOL_INFO[TOOLS] = {{G_BRUSH, "Brush (B)"}, {G_ERASER, "Eraser (E)"}, {G_LINE, "Line (L)"}, {G_RECT, "Rectangle (R)"}, {G_ELLIPSE, "Ellipse (O)"}, {G_BUCKET, "Fill (F)"}, {G_PIPETTE, "Pick a colour (I)"}, {G_TYPE, "Text (T)"}};
static const uint32_t PALETTE[] = {0x000000, 0x3C3C43, 0x8E8E93, 0xC7C7CC, 0xFFFFFF, 0x7A1E16, 0xE5382E, 0xFF6B62, 0xFF9F0A, 0xFFD60A, 0x1E6B34, 0x30D158, 0x9BE8B0, 0x0B4F6C, 0x40C8E0, 0x0A3D91, 0x0A84FF, 0x8FC7FF, 0x5E35B1, 0xBF5AF2, 0xFF7AB8, 0x8B5A2B, 0xD9A066, 0xF5D7B2};
#define COLORS ((int)(sizeof(PALETTE) / sizeof(*PALETTE)))
#define TOOL_W 60
#define STEPS 14
static uint32_t *doc, *base; static int dw, dh; static struct { uint32_t* pixels; int w, h; } undo[STEPS], redo[STEPS]; static int undo_n, redo_n;
static int tool = BRUSH, size = 6, zoom = 0, pan_x, pan_y; static uint32_t color = 0x0A84FF; static bool filled, changed;   /* zoom: percent, 0 fits */
static int last_x, last_y, from_x, from_y; static bool drawing, sizing, panning; static char file[1024];
static int view_x, view_y, view_w, view_h, shown = 100, words_x, words_y;

/* ---- pixels ---- */
static void dot(int x, int y, uint32_t c, float a) { if (x < 0 || y < 0 || x >= dw || y >= dh || a <= 0) return; uint32_t* p = &doc[(size_t)y * dw + x]; *p = a >= 1 ? c : ui_mix_colors(*p, c, (int)(a * 255)); }
static void stroke(float ax, float ay, float bx, float by, float width, uint32_t c) {   /* a line with round ends */
    float r = width / 2, dx = bx - ax, dy = by - ay, l = dx * dx + dy * dy; int x0 = (int)(fminf(ax, bx) - r - 1), x1 = (int)(fmaxf(ax, bx) + r + 2), y0 = (int)(fminf(ay, by) - r - 1), y1 = (int)(fmaxf(ay, by) + r + 2);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > dw) x1 = dw; if (y1 > dh) y1 = dh;
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) { float px = x + 0.5f, py = y + 0.5f, t = l > 0 ? ((px - ax) * dx + (py - ay) * dy) / l : 0; t = t < 0 ? 0 : t > 1 ? 1 : t; float qx = ax + t * dx - px, qy = ay + t * dy - py; dot(x, y, c, r - sqrtf(qx * qx + qy * qy) + 0.5f); }
}
static void rectangle(int x0, int y0, int x1, int y1) {
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; } if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (filled) { for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < dh; y++) for (int x = x0 < 0 ? 0 : x0; x <= x1 && x < dw; x++) doc[(size_t)y * dw + x] = color; return; }
    stroke(x0, y0, x1, y0, size, color); stroke(x1, y0, x1, y1, size, color); stroke(x1, y1, x0, y1, size, color); stroke(x0, y1, x0, y0, size, color);
}
static void ellipse(int x0, int y0, int x1, int y1) {
    float cx = (x0 + x1) / 2.0f, cy = (y0 + y1) / 2.0f, rx = (float)abs(x1 - x0) / 2, ry = (float)abs(y1 - y0) / 2; if (rx < 1) rx = 1; if (ry < 1) ry = 1;
    if (filled) { for (int y = (int)(cy - ry) - 1; y <= (int)(cy + ry) + 1; y++) for (int x = (int)(cx - rx) - 1; x <= (int)(cx + rx) + 1; x++) { float dx = (x + 0.5f - cx) / rx, dy = (y + 0.5f - cy) / ry, d = sqrtf(dx * dx + dy * dy); dot(x, y, color, (1 - d) * fminf(rx, ry) + 0.5f); } return; }
    int steps = (int)((rx + ry) / 2) + 16; float px = cx + rx, py = cy; for (int i = 1; i <= steps; i++) { float t = 6.2831853f * i / steps, x = cx + rx * cosf(t), y = cy + ry * sinf(t); stroke(px, py, x, y, size, color); px = x; py = y; }
}
static bool near_color(uint32_t a, uint32_t b) { int r = (int)(a >> 16 & 255) - (int)(b >> 16 & 255), g = (int)(a >> 8 & 255) - (int)(b >> 8 & 255), l = (int)(a & 255) - (int)(b & 255); return r * r + g * g + l * l <= 24 * 24; }
static void flood(int x, int y) {
    if (x < 0 || y < 0 || x >= dw || y >= dh) return;
    uint32_t old = doc[(size_t)y * dw + x]; unsigned char* seen = calloc((size_t)dw, (size_t)dh); int *stack = malloc((size_t)dw * dh * sizeof(int)), n = 0; if (!seen || !stack) { free(seen); free(stack); return; }
    stack[n++] = y * dw + x; seen[y * dw + x] = 1;
    while (n) { int at = stack[--n], cx = at % dw, cy = at / dw; doc[at] = color;
        static const int ox[] = {1, -1, 0, 0}, oy[] = {0, 0, 1, -1}; for (int k = 0; k < 4; k++) { int nx = cx + ox[k], ny = cy + oy[k]; if (nx < 0 || ny < 0 || nx >= dw || ny >= dh) continue; int to = ny * dw + nx; if (!seen[to] && near_color(doc[to], old)) { seen[to] = 1; stack[n++] = to; } } }
    free(seen); free(stack);
}
/* ---- history ---- */
static uint32_t* copy_of(const uint32_t* p, int w, int h) { uint32_t* c = malloc((size_t)w * h * 4); if (c) memcpy(c, p, (size_t)w * h * 4); return c; }
static void remember(void) {
    for (int i = 0; i < redo_n; i++) free(redo[i].pixels); redo_n = 0; uint32_t* c = copy_of(doc, dw, dh); if (!c) return;
    if (undo_n == STEPS) { free(undo[0].pixels); memmove(undo, undo + 1, sizeof(undo[0]) * (STEPS - 1)); undo_n--; } undo[undo_n].pixels = c; undo[undo_n].w = dw; undo[undo_n++].h = dh; changed = true;
}
static void step(bool back) {
    if (back ? !undo_n : !redo_n) return;
    if (back) { redo[redo_n].pixels = doc; redo[redo_n].w = dw; redo[redo_n++].h = dh; undo_n--; doc = undo[undo_n].pixels; dw = undo[undo_n].w; dh = undo[undo_n].h; }
    else { undo[undo_n].pixels = doc; undo[undo_n].w = dw; undo[undo_n++].h = dh; redo_n--; doc = redo[redo_n].pixels; dw = redo[redo_n].w; dh = redo[redo_n].h; }
    changed = true;
}
/* ---- files ---- */
static struct { void* lib; void* (*load)(const char*, void**); void* (*wrap)(const unsigned char*, int, int, int, int, int, int, void*, void*); int (*save)(void*, const char*, const char*, char**, char**, void**); int (*w)(void*), (*h)(void*), (*stride)(void*), (*channels)(void*); unsigned char* (*data)(void*); void (*unref)(void*); } px;
static bool pixbuf(void) {
    if (px.lib) return true;
    void* lib = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_NOW | RTLD_LOCAL); if (!lib) return false;
    px.load = dlsym(lib, "gdk_pixbuf_new_from_file"); px.wrap = dlsym(lib, "gdk_pixbuf_new_from_data"); px.save = dlsym(lib, "gdk_pixbuf_savev"); px.w = dlsym(lib, "gdk_pixbuf_get_width"); px.h = dlsym(lib, "gdk_pixbuf_get_height"); px.stride = dlsym(lib, "gdk_pixbuf_get_rowstride"); px.channels = dlsym(lib, "gdk_pixbuf_get_n_channels"); px.data = dlsym(lib, "gdk_pixbuf_get_pixels"); px.unref = dlsym(lib, "g_object_unref");
    if (!px.load || !px.wrap || !px.save || !px.w || !px.h || !px.stride || !px.channels || !px.data || !px.unref) { dlclose(lib); return false; }
    px.lib = lib; return true;
}
static bool blank(int w, int h, uint32_t c) { uint32_t* p = malloc((size_t)w * h * 4); if (!p) return false; for (int i = 0; i < w * h; i++) p[i] = c; free(doc); doc = p; dw = w; dh = h; return true; }
static const char* base_name(void) { const char* s = strrchr(file, '/'); return file[0] ? (s ? s + 1 : file) : "Untitled drawing"; }
static bool open_file(const char* path) {
    void* image = pixbuf() ? px.load(path, NULL) : NULL; if (!image) { ui_toast("This picture cannot be opened."); return false; }
    int w = px.w(image), h = px.h(image), stride = px.stride(image), n = px.channels(image); const unsigned char* data = px.data(image);
    if (w < 1 || h < 1 || w > 8192 || h > 8192 || (int64_t)w * h > 24000000 || n < 3 || !blank(w, h, 0xFFFFFF)) { px.unref(image); ui_toast("This picture is too large."); return false; }
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { const unsigned char* p = data + (size_t)y * stride + x * n; uint32_t c = (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; doc[(size_t)y * w + x] = n == 4 ? ui_mix_colors(0xFFFFFF, c, p[3]) : c; }
    px.unref(image); snprintf(file, sizeof(file), "%s", path); while (undo_n) free(undo[--undo_n].pixels); while (redo_n) free(redo[--redo_n].pixels); changed = false; zoom = pan_x = pan_y = 0; return true;
}
static bool save_to(const char* path) {
    unsigned char* rgb = malloc((size_t)dw * dh * 3); if (!rgb || !pixbuf()) { free(rgb); ui_toast("The PNG library is missing: the drawing is not saved."); return false; }
    for (int i = 0; i < dw * dh; i++) { rgb[i * 3] = (unsigned char)(doc[i] >> 16); rgb[i * 3 + 1] = (unsigned char)(doc[i] >> 8); rgb[i * 3 + 2] = (unsigned char)doc[i]; }
    void* image = px.wrap(rgb, 0, 0, 8, dw, dh, dw * 3, NULL, NULL); char part[1100]; snprintf(part, sizeof(part), "%s.XXXXXX", path); int fd = image ? mkostemp(part, O_CLOEXEC) : -1;   /* a new file: a fixed name could be a link that came with an unpacked archive */
    if (fd >= 0) { if (fchmod(fd, 0644)) {} close(fd); }
    bool ok = fd >= 0 && px.save(image, part, "png", NULL, NULL, NULL) && !rename(part, path); if (image) px.unref(image); free(rgb); if (!ok) { if (fd >= 0) unlink(part); ui_toast("The drawing could not be saved there."); return false; }
    snprintf(file, sizeof(file), "%s", path); changed = false; printf("[64] AURORA PAINT SAVED %dx%d %s\n", dw, dh, path); fflush(stdout); ui_toastf("Saved as %s", base_name()); return true;
}
static void pictures(char* out, size_t n) { const char* home = getenv("HOME"); snprintf(out, n, "%s/Pictures", home && home[0] == '/' ? home : "/home/nexus"); mkdir(out, 0755); }
static void named(const char* text) { if (!text) return; char path[1024]; if (text[0] == '/') snprintf(path, sizeof(path), "%s", text); else { char dir[512]; pictures(dir, sizeof(dir)); snprintf(path, sizeof(path), "%s/%s", dir, text); } size_t n = strlen(path); if (n < 4 || strcasecmp(path + n - 4, ".png")) { if (n + 5 < sizeof(path)) strcat(path, ".png"); } save_to(path); }
static void save_as(void) { char name[80]; time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); strftime(name, sizeof(name), "Drawing %Y-%m-%d %H.%M.%S", &tm); ui_ask_text("Save drawing", "It is stored as a PNG picture in your Pictures folder.", file[0] ? base_name() : name, "Save", -1, named); }
static void opened(const char* text) { if (!text) return; char path[1024]; if (text[0] == '/') snprintf(path, sizeof(path), "%s", text); else { char dir[512]; pictures(dir, sizeof(dir)); snprintf(path, sizeof(path), "%s/%s", dir, text); } open_file(path); }
static void start_new(bool yes) { if (!yes) return; while (undo_n) free(undo[--undo_n].pixels); while (redo_n) free(redo[--redo_n].pixels); blank(1280, 800, 0xFFFFFF); file[0] = 0; changed = false; zoom = pan_x = pan_y = 0; }
static void leave(bool yes) { if (yes) app_quit(); }
static bool closing(void) { if (!changed) return true; ui_ask("Discard this drawing?", "It has changes that are not saved. Press Cancel and then Ctrl+S to keep them.", "Discard", UI_DANGER, leave); return false; }
/* ---- view ---- */
static void to_doc(int x, int y, int* px_, int* py_) { *px_ = (int)floorf((x - view_x) * (float)dw / view_w); *py_ = (int)floorf((y - view_y) * (float)dh / view_h); }
static void zoom_by(int factor) { int z = shown * factor / 100; if (z == shown) z += factor > 100 ? 1 : -1; zoom = z < 5 ? 5 : z > 1600 ? 1600 : z; }
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); char text[140]; int bottom = 58, ax = TOOL_W, ay = UI_HEADER, aw = w - TOOL_W, ah = h - UI_HEADER - bottom;
    ui_fill(ax, ay, aw, ah, 0x131417); int fit_w = (aw - 40) * 100 / dw, fit_h = (ah - 40) * 100 / dh; shown = zoom ? zoom : fit_w < fit_h ? fit_w : fit_h; if (shown > 100 && !zoom) shown = 100; if (shown < 1) shown = 1;
    view_w = dw * shown / 100; view_h = dh * shown / 100; if (view_w < 1) view_w = 1; if (view_h < 1) view_h = 1; int mx = view_w > aw - 40 ? (view_w - aw + 40) / 2 : 0, my = view_h > ah - 40 ? (view_h - ah + 40) / 2 : 0; if (pan_x > mx) pan_x = mx; if (pan_x < -mx) pan_x = -mx; if (pan_y > my) pan_y = my; if (pan_y < -my) pan_y = -my;
    view_x = ax + (aw - view_w) / 2 + pan_x; view_y = ay + (ah - view_h) / 2 + pan_y; ui_hot(UI_ID(PAPER, 0), ax, ay, aw, ah); ui_hand(tool == PIPETTE || tool == BUCKET || tool >= LINE ? UI_CURSOR_CROSS : UI_CURSOR_CROSS);
    if (view_x > ax && view_y > ay) ui_shadow(view_x, view_y, view_w, view_h, 2, 16, 110, 5); ui_image(view_x, view_y, view_w, view_h, doc, dw, dh, dw, false);
    int cx, cy; app_pointer(&cx, &cy); if ((tool == BRUSH || tool == ERASER) && ui_over(UI_ID(PAPER, 0))) { int r = size * shown / 200; if (r > 3) { ui_ring(cx, cy, r, 1, 0x000000, 150); ui_ring(cx, cy, r + 1, 1, 0xFFFFFF, 170); } }
    /* header */
    ui_fill(0, 0, w, UI_HEADER, UI_BG); ui_hair(0, UI_HEADER - 1, w); snprintf(text, sizeof(text), "%s%s", base_name(), changed ? " *" : ""); int right = w - 14, save_w = ui_button_w("Save", G_SAVE); ui_button(UI_ID(ACTION, A_SAVE), right - save_w, 11, save_w, 30, "Save", G_SAVE, UI_PRIMARY); right -= save_w + 8;
    ui_icon_button(UI_ID(ACTION, A_MENU), right - 32, 10, 32, G_MORE, 0, "More"); right -= 40; ui_icon_button(UI_ID(ACTION, A_REDO), right - 32, 10, 32, G_REDO, redo_n ? 0 : UI_OFF, "Redo (Ctrl+Shift+Z)"); right -= 34; ui_icon_button(UI_ID(ACTION, A_UNDO), right - 32, 10, 32, G_UNDO, undo_n ? 0 : UI_OFF, "Undo (Ctrl+Z)"); right -= 44;
    ui_txt_fit(UI_LIGHTS + 6, 26, right - UI_LIGHTS - 16, text, 15, 1, UI_TEXT);
    /* tools */
    ui_fill(0, UI_HEADER, TOOL_W, h - UI_HEADER, UI_SIDE); ui_vhair(TOOL_W, UI_HEADER, h - UI_HEADER); int step_y = (h - UI_HEADER - 70) / TOOLS; if (step_y > 46) step_y = 46; for (int i = 0; i < TOOLS; i++) ui_icon_button(UI_ID(TOOL, i), 10, UI_HEADER + 10 + i * step_y, step_y - 6 < 40 ? step_y - 6 : 40, TOOL_INFO[i].glyph, tool == i ? UI_ON : 0, TOOL_INFO[i].tip);
    /* colours and size */
    int by = h - bottom; ui_fill(TOOL_W + 1, by, w - TOOL_W - 1, bottom, UI_BG); ui_hair(TOOL_W, by, w - TOOL_W); ui_dot(TOOL_W / 2, h - 30, 17, 0x4B4D55); ui_dot(TOOL_W / 2, h - 30, 15, color);
    int room = w - TOOL_W - 14 - 330, each = room / (COLORS / 2); if (each > 26) each = 26; if (each < 14) each = 14;
    for (int i = 0; i < COLORS; i++) { int x = TOOL_W + 14 + i % (COLORS / 2) * each, y = by + 8 + i / (COLORS / 2) * 22, s = each - 4 < 20 ? each - 4 : 20; ui_hot(UI_ID(COLOR, i), x, y, s, 20); ui_box(x, y, s, 20, 5, PALETTE[i]); ui_stroke(x, y, s, 20, 5, 40); if (PALETTE[i] == color) { ui_stroke_color(x - 2, y - 2, s + 4, 24, 7, ui_accent, 255); ui_stroke_color(x - 1, y - 1, s + 2, 22, 6, ui_accent, 255); } }
    int sx = w - 316; ui_txt(sx, by + 29, "Size", 12, 0, UI_SUB); ui_slider(UI_ID(SIZE, 0), sx + 36, by + 19, 84, (size - 1) * 1000 / 79); snprintf(text, sizeof(text), "%d", size); ui_txt(sx + 132, by + 29, text, 12, 0, UI_SUB);
    ui_icon_button(UI_ID(FILLED, 0), sx + 160, by + 14, 30, filled ? G_STOP : G_RECT, filled ? UI_ON : 0, filled ? "Shapes are filled" : "Shapes are outlines"); ui_icon_button(UI_ID(ACTION, A_OUT), sx + 200, by + 14, 30, G_MINUS, 0, "Zoom out"); snprintf(text, sizeof(text), "%d%%", shown); ui_button(UI_ID(ACTION, A_FIT), sx + 231, by + 14, 44, 30, text, 0, UI_GHOST); ui_icon_button(UI_ID(ACTION, A_IN), sx + 276, by + 14, 30, G_PLUS, 0, "Zoom in");
}
static void action(int i) {
    switch (i) {
    case A_UNDO: step(true); break; case A_REDO: step(false); break; case A_SAVE: if (file[0]) save_to(file); else save_as(); break; case A_SAVE_AS: save_as(); break;
    case A_NEW: if (changed) ui_ask("Start a new drawing?", "The current drawing has changes that are not saved.", "Discard", UI_DANGER, start_new); else start_new(true); break;
    case A_OPEN: ui_ask_text("Open a picture", "Name of a picture in your Pictures folder, or a full path.", "", "Open", 0, opened); break;
    case A_CLEAR: remember(); for (int k = 0; k < dw * dh; k++) doc[k] = 0xFFFFFF; break;
    case A_IN: zoom_by(125); break; case A_OUT: zoom_by(80); break; case A_FIT: zoom = pan_x = pan_y = 0; break;
    case A_MENU: { static const struct ui_item items[] = {{A_NEW, "New drawing", G_FILE, 0, "Ctrl+N"}, {A_OPEN, "Open...", G_FOLDER, 0, "Ctrl+O"}, {A_SAVE_AS, "Save as...", G_SAVE, 0, "Ctrl+Shift+S"}, {0, NULL, 0, 0, NULL}, {A_CLEAR, "Clear everything", G_TRASH, UI_DANGER, NULL}}; int w; window_content_px(0, NULL, NULL, &w, NULL); ui_menu(w - 240, 48, items, 5, action); break; }
    }
}
static void written(const char* text) { if (!text) return; remember(); int s = size * 3 + 10; aurora_text_run(text, (int)strlen(text), s * 64, 0, words_x, words_y + s / 3, color, doc, dw, dh, dw); }
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit);
    switch (UI_KIND(hit)) {
    case TOOL: tool = i; break; case COLOR: color = PALETTE[i]; if (tool == ERASER || tool == PIPETTE) tool = BRUSH; break; case ACTION: action(i); break; case FILLED: filled = !filled; break;
    }
}
static void drag(int x, int y, int phase) {
    int px_, py_; to_doc(x, y, &px_, &py_); int hit = phase == 0 ? ui_at(x, y) : 0;
    if (phase == 0) {
        sizing = UI_KIND(hit) == SIZE; drawing = false; if (UI_KIND(hit) != PAPER || ui_overlay_open()) { if (sizing) { int w; window_content_px(0, NULL, NULL, &w, NULL); size = 1 + ui_slider_at(w - 280, 84, x) * 79 / 1000; } return; }
        from_x = last_x = px_; from_y = last_y = py_;
        if (tool == PIPETTE) { if (px_ >= 0 && py_ >= 0 && px_ < dw && py_ < dh) { color = doc[(size_t)py_ * dw + px_] & 0xFFFFFF; tool = BRUSH; } return; }
        if (tool == WORDS) { words_x = px_; words_y = py_; ui_ask_text("Add text", "It is written in the current colour. The size follows the size slider.", "", "Add", 0, written); return; }
        remember(); if (tool == BUCKET) { flood(px_, py_); return; }
        drawing = true; if (tool >= LINE) { free(base); base = copy_of(doc, dw, dh); } if (tool <= ERASER) stroke(px_ + 0.5f, py_ + 0.5f, px_ + 0.5f, py_ + 0.5f, size, tool == ERASER ? 0xFFFFFF : color); return;
    }
    if (sizing) { int w; window_content_px(0, NULL, NULL, &w, NULL); size = 1 + ui_slider_at(w - 280, 84, x) * 79 / 1000; if (phase == 2) sizing = false; return; }
    if (!drawing) return;
    if (tool <= ERASER) stroke(last_x + 0.5f, last_y + 0.5f, px_ + 0.5f, py_ + 0.5f, size, tool == ERASER ? 0xFFFFFF : color);
    else if (base) {
        if (app_mods() & APP_SHIFT) { int dx = px_ - from_x, dy = py_ - from_y; if (tool == LINE) { if (abs(dx) > 2 * abs(dy)) py_ = from_y; else if (abs(dy) > 2 * abs(dx)) px_ = from_x; else py_ = from_y + (dy < 0 ? -abs(dx) : abs(dx)); } else py_ = from_y + (dy < 0 ? -abs(dx) : abs(dx)); }
        memcpy(doc, base, (size_t)dw * dh * 4); if (tool == LINE) stroke(from_x + 0.5f, from_y + 0.5f, px_ + 0.5f, py_ + 0.5f, size, color); else if (tool == RECT) rectangle(from_x, from_y, px_, py_); else ellipse(from_x, from_y, px_, py_);
    }
    last_x = px_; last_y = py_; if (phase == 2) drawing = false;
}
static void context(int x, int y) { if (UI_KIND(ui_at(x, y)) != PAPER) return; static const struct ui_item items[] = {{A_UNDO, "Undo", G_UNDO, 0, "Ctrl+Z"}, {A_REDO, "Redo", G_REDO, 0, "Ctrl+Shift+Z"}, {0, NULL, 0, 0, NULL}, {A_IN, "Zoom in", G_ZOOM_IN, 0, "+"}, {A_OUT, "Zoom out", G_ZOOM_OUT, 0, "-"}, {A_FIT, "Fit to window", G_FIT, 0, "0"}}; ui_menu(x, y, items, 6, action); }
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; if (app_mods() & APP_CTRL) { zoom_by(dy < 0 ? 115 : 87); return; } if (app_mods() & APP_SHIFT) { dx = dy; dy = 0; } pan_x -= dx; pan_y -= dy; }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (mods & APP_CTRL) { if (sym == XKB_KEY_z) step(true); else if (sym == XKB_KEY_Z || sym == XKB_KEY_y) step(false); else if (sym == XKB_KEY_s) action(A_SAVE); else if (sym == XKB_KEY_S) save_as(); else if (sym == XKB_KEY_n) action(A_NEW); else if (sym == XKB_KEY_o) action(A_OPEN); return true; }
    switch (utf8[0]) { case 'b': tool = BRUSH; break; case 'e': tool = ERASER; break; case 'l': tool = LINE; break; case 'r': tool = RECT; break; case 'o': tool = ELLIPSE; break; case 'f': tool = BUCKET; break; case 'i': tool = PIPETTE; break; case 't': tool = WORDS; break; case '[': if (size > 1) size--; break; case ']': if (size < 80) size++; break; case '+': case '=': zoom_by(125); break; case '-': zoom_by(80); break; case '0': zoom = 0; break; }
    return true;
}
static bool tick(void) { static int ox, oy; int x, y; app_pointer(&x, &y); bool moved = (x != ox || y != oy) && (tool == BRUSH || tool == ERASER) && size * shown / 200 > 3; ox = x; oy = y; return moved; }
static void cleanup(void) { free(doc); free(base); while (undo_n) free(undo[--undo_n].pixels); while (redo_n) free(redo[--redo_n].pixels); (void)panning; }
int paint_app_open(const char* path) {
    static const struct app_hooks hooks = {.key = key, .context = context, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 16, .close = closing, .cleanup = cleanup}; if (!blank(1280, 800, 0xFFFFFF)) return -1; if (path) open_file(path);
    int id = window_create("Paint", 0, 0, 120, 44, draw, NULL); if (id < 0) return id;
    app_size(1000, 700, 620, 460); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
