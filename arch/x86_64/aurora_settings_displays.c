/* Settings > Displays: arrangement by drag (snapped edge to edge), main display, resolution, scale, mirroring and
 * on/off per display. Changes apply at once through the control socket ("apply-displays", saved by the desktop in
 * ~/.aurora/displays.conf); a resolution or scale change asks to be kept and reverts after 15 seconds otherwise.
 * Scales: 100, 125, 150, 175, 200 and 300 % (fractional ones through wp_fractional_scale_v1 + wp_viewporter). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_host.h"
#include "aurora_settings.h"
#include "aurora_ui.h"

#define DISPLAYS 8
#define MODES 48
struct display {
    char name[32], model[40], mirror[32]; bool enabled, primary;
    int x, y, w, h, mode_w, mode_h, refresh, scale;
    struct { int w, h, refresh; bool preferred; } modes[MODES]; int mode_count;
};
static struct display displays[DISPLAYS], previous[DISPLAYS]; static int count, previous_count, selected;
static char backend[16];
static int area_x, area_y, area_w, area_h; static double factor; static int origin_x, origin_y;   /* arrangement view */
static int dragging = -1, drag_dx, drag_dy, drag_x, drag_y; static bool moved;
static uint64_t confirm_until;   /* a pending "keep these settings?" question */
static int rects[DISPLAYS][4];   /* last reported arrangement rectangles */
#define SCALES 6
static const int SCALE_VALUES[SCALES] = {100, 125, 150, 175, 200, 300};   /* percent; Aurora renders fractional scales natively */
enum { DISPLAY = 1, SELECT, MAIN, ENABLE, USE, PREV, NEXT, MODE, RATE, SCALE, KEEP, REVERT };
struct rect { int x, y, w, h; };
static struct rect hit_main, hit_res_prev, hit_res_next, hit_scale, hit_use, hit_enable, hit_keep, hit_revert, hit_select;

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static bool inside(int x, int y, int rx, int ry, int rw, int rh) { return x >= rx && y >= ry && x < rx + rw && y < ry + rh; }
static void report(void);
static void load(void) {
    char* text = malloc(65536); if (!text) return;
    if (!settings_request("displays\n", text, 65536)) { settings_message(text); free(text); return; }
    char selected_name[32] = ""; if (selected >= 0 && selected < count) snprintf(selected_name, sizeof(selected_name), "%s", displays[selected].name);
    count = 0; memset(displays, 0, sizeof(displays)); memset(rects, 0, sizeof(rects));
    for (char* line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (!strncmp(line, "backend ", 8)) snprintf(backend, sizeof(backend), "%s", line + 8);
        else if (!strncmp(line, "output ", 7) && count < DISPLAYS) {
            struct display* d = &displays[count++]; char mirror[32] = "-", model[40] = "-"; int enabled = 0, primary = 0;
            sscanf(line, "output %31s enabled=%d primary=%d x=%d y=%d w=%d h=%d mode=%dx%d@%d scale=%d mirror=%31s", d->name, &enabled, &primary,
                   &d->x, &d->y, &d->w, &d->h, &d->mode_w, &d->mode_h, &d->refresh, &d->scale, mirror);
            char* m = strstr(line, " model="); if (m) sscanf(m, " model=%39s", model);
            d->enabled = enabled; d->primary = primary; snprintf(d->mirror, sizeof(d->mirror), "%s", strcmp(mirror, "-") ? mirror : "");
            snprintf(d->model, sizeof(d->model), "%s", strcmp(model, "-") ? model : "Display"); for (char* p = d->model; *p; p++) if (*p == '_') *p = ' ';
        } else if (!strncmp(line, "mode ", 5)) {
            char name[32]; int w, h, r;
            if (sscanf(line, "mode %31s %dx%d@%d", name, &w, &h, &r) != 4) continue;
            for (int i = 0; i < count; i++) if (!strcmp(displays[i].name, name) && displays[i].mode_count < MODES) {
                struct display* d = &displays[i]; d->modes[d->mode_count].w = w; d->modes[d->mode_count].h = h; d->modes[d->mode_count].refresh = r;
                d->modes[d->mode_count].preferred = strstr(line, "preferred") != NULL; d->mode_count++;
            }
        }
    }
    free(text);
    for (int i = 0; i < count; i++) {   /* largest first, then by refresh rate */
        struct display* d = &displays[i];
        for (int a = 1; a < d->mode_count; a++) for (int b = a; b > 0; b--) {
            int64_t p = (int64_t)d->modes[b - 1].w * d->modes[b - 1].h, q = (int64_t)d->modes[b].w * d->modes[b].h;
            if (p > q || (p == q && d->modes[b - 1].refresh >= d->modes[b].refresh)) break;
            typeof(d->modes[0]) swap = d->modes[b - 1]; d->modes[b - 1] = d->modes[b]; d->modes[b] = swap;
        }
    }
    selected = 0; for (int i = 0; i < count; i++) if (!strcmp(displays[i].name, selected_name)) selected = i;
    settings_redraw();
}
/* Apply the layout in displays[]; remember the previous one for a revert when ask is set. */
static bool apply(bool ask) {
    char request[4096]; size_t used = (size_t)snprintf(request, sizeof(request), "apply-displays\n");
    for (int i = 0; i < count && used < sizeof(request); i++) {
        struct display* d = &displays[i];
        used += (size_t)snprintf(request + used, sizeof(request) - used, "display %s enabled=%d primary=%d x=%d y=%d mode=%dx%d@%d scale=%d mirror=%s\n", d->name,
                                 d->enabled, d->primary, d->x, d->y, d->mode_w, d->mode_h, d->refresh, d->scale, d->mirror[0] ? d->mirror : "-");
    }
    if (used + 5 > sizeof(request)) { settings_message("Too many displays."); return false; }
    strcat(request, "end\n");
    char reply[512];
    if (!settings_request(request, reply, sizeof(reply))) { char text[600]; snprintf(text, sizeof(text), "Could not change the displays: %s", reply); settings_message(text); load(); return false; }
    printf("[64] SETTINGS DISPLAYS APPLIED%s\n", ask ? " (confirm)" : ""); fflush(stdout);
    if (ask) confirm_until = now_ms() + 15000; else confirm_until = 0;
    if (!ask && !strstr(reply, "not-saved")) settings_message("Display settings saved");
    load(); return true;
}
static void snapshot(void) { memcpy(previous, displays, sizeof(previous)); previous_count = count; }
static void revert(void) {
    confirm_until = 0; if (!previous_count) return;
    memcpy(displays, previous, sizeof(displays)); count = previous_count; apply(false);
    settings_message("The previous display settings are back"); printf("[64] SETTINGS DISPLAYS REVERTED\n"); fflush(stdout);
}
static int mode_index(const struct display* d) {
    for (int k = 0; k < d->mode_count; k++) if (d->modes[k].w == d->mode_w && d->modes[k].h == d->mode_h && d->modes[k].refresh == d->refresh) return k;
    return -1;
}

static void enter(void) { confirm_until = 0; dragging = -1; load(); }
static void leave(void) { if (confirm_until) revert(); }
static struct rect place(int x, int y, int w, int h) { return (struct rect){x, y, w, h}; }
static int arrangement(int x, int y, int w) {
    int shown = 0; for (int i = 0; i < count; i++) shown += displays[i].enabled && !displays[i].mirror[0];
    area_x = x; area_y = y; area_w = w; area_h = shown > 1 ? 236 : 168; ui_card(area_x, area_y, area_w, area_h);
    int left = 1 << 30, top = 1 << 30, right = -(1 << 30), bottom = -(1 << 30);
    for (int i = 0; i < count; i++) { struct display* d = &displays[i]; if (!d->enabled || d->mirror[0]) continue;
        int dx = i == dragging ? drag_x : d->x, dy = i == dragging ? drag_y : d->y;
        if (dx < left) left = dx; if (dy < top) top = dy; if (dx + d->w > right) right = dx + d->w; if (dy + d->h > bottom) bottom = dy + d->h; }
    if (right <= left) { right = left + 1; bottom = top + 1; }
    int foot = shown > 1 ? 26 : 0; double fx = (double)(area_w - 60) / (right - left), fy = (double)(area_h - 36 - foot) / (bottom - top);
    if (dragging < 0) { factor = fx < fy ? fx : fy; if (factor > 0.2) factor = 0.2;
        origin_x = area_x + (area_w - (int)((right - left) * factor)) / 2 - (int)(left * factor); origin_y = area_y + (area_h - foot - (int)((bottom - top) * factor)) / 2 - (int)(top * factor); }
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < count; i++) {   /* the dragged one on top */
        struct display* d = &displays[i]; if (!d->enabled || d->mirror[0] || (i == dragging) != (pass == 1)) continue;
        int dx = i == dragging ? drag_x : d->x, dy = i == dragging ? drag_y : d->y, id = UI_ID(DISPLAY, i); bool on = i == selected && count > 1;
        int rx = origin_x + (int)(dx * factor), ry = origin_y + (int)(dy * factor), rw = (int)(d->w * factor), rh = (int)(d->h * factor); ui_hot(id, rx, ry, rw, rh); if (shown > 1) ui_hand(UI_CURSOR_HAND);
        ui_tint(rx + 1, ry + 4, rw, rh, 6, 0x000000, 70); ui_grad(rx, ry, rw, rh, 6, on || count == 1 ? 0x4B7BE8 : 0x4A5470, on || count == 1 ? 0x6A3FB8 : 0x363D54);
        if (d->primary) ui_tint(rx + 3, ry + 3, rw - 6, 5, 2, 0xFFFFFF, 220);   /* the menu bar marks the main display */
        if (on) { ui_stroke_color(rx - 2, ry - 2, rw + 4, rh + 4, 8, ui_accent, 255); ui_stroke_color(rx - 1, ry - 1, rw + 2, rh + 2, 7, ui_accent, 255); } else ui_stroke(rx, ry, rw, rh, 6, ui_over(id) ? 110 : 50);
        char size[40]; snprintf(size, sizeof(size), "%d \xC3\x97 %d", d->mode_w, d->mode_h); ui_txt_fit_c(rx + rw / 2, ry + rh / 2 - 7, rw - 12, d->name, 14, 1, 0xFFFFFF); ui_txt_fit_c(rx + rw / 2, ry + rh / 2 + 12, rw - 12, size, 12, 0, 0xE4E7F2);
        for (int k = 0; k < count; k++) if (displays[k].mirror[0] && !strcmp(displays[k].mirror, d->name)) ui_txt_fit_c(rx + rw / 2, ry + rh / 2 + 29, rw - 12, "mirrored", 11, 0, 0xE4E7F2);
        if (dragging < 0 && (rects[i][0] != rx || rects[i][1] != ry || rects[i][2] != rw || rects[i][3] != rh)) {   /* window-local rectangle (tests) */
            rects[i][0] = rx; rects[i][1] = ry; rects[i][2] = rw; rects[i][3] = rh;
            printf("[64] SETTINGS LAYOUT %s x=%d y=%d w=%d h=%d\n", d->name, rx, ry, rw, rh); fflush(stdout);
        }
    }
    if (shown > 1) ui_txt_c(area_x + area_w / 2, area_y + area_h - 16, "Drag the displays to match your desk. The white bar marks the main one.", 12, 0, UI_SUB);
    return y + area_h;
}
static int rates(const struct display* d, int* list, int size) {   /* the refresh rates of this resolution, as mode indices */
    int n = 0; for (int k = 0; k < d->mode_count && n < size; k++) if (d->modes[k].w == d->mode_w && d->modes[k].h == d->mode_h) { bool same = false; for (int j = 0; j < n; j++) same |= d->modes[list[j]].refresh == d->modes[k].refresh; if (!same) list[n++] = k; }
    return n;
}
static void draw_popup(int id, int x, int y, int w, const char* text) {   /* a button that opens a list */
    ui_button(id, x, y, w, 30, "", 0, 0); ui_txt_fit(x + 12, y + 15, w - 40, text, 13, 1, UI_TEXT); ui_glyph(G_DOWN, x + w - 24, y + 8, 14, UI_SUB);
}
static int draw(int x, int y, int w) {
    memset(&hit_main, 0, sizeof(hit_main)); memset(&hit_use, 0, sizeof(hit_use)); memset(&hit_enable, 0, sizeof(hit_enable)); memset(&hit_select, 0, sizeof(hit_select));
    memset(&hit_res_prev, 0, sizeof(hit_res_prev)); memset(&hit_res_next, 0, sizeof(hit_res_next)); memset(&hit_scale, 0, sizeof(hit_scale));
    if (!count) { ui_empty(x + w / 2, y + 150, G_DISPLAY, "No displays", "The desktop did not name any display."); return y + 260; }
    y = arrangement(x, y, w) + 16;
    if (count > 1) {   /* every display: mirrored and switched-off ones are not in the arrangement */
        const char* names[DISPLAYS]; for (int i = 0; i < count; i++) names[i] = displays[i].name;
        int sw = 140 * count > w ? w : 140 * count; hit_select = place(x + (w - sw) / 2, y, sw, 30); ui_segments(UI_ID(SELECT, 0), hit_select.x, y, sw, 30, names, count, selected); y += 44;
    }
    struct display* d = &displays[selected]; int list[MODES], n = rates(d, list, MODES), rows = (d->enabled ? 3 : 0) + (d->primary ? 0 : 1 + d->enabled), right = x + w - 16;
    y = set_head(x, y, w, strcmp(d->model, "Display") ? d->model : d->name, NULL); ui_card(x, y, w, rows * SET_ROW); int top = y;
#define LINE() do { if (y != top) set_line(x, y, w); } while (0)
    if (!d->primary) {
        bool choice = d->enabled && !d->mirror[0]; int bw = ui_button_w("Make it the main display", 0);
        set_row(x, y, w, SET_ROW, "Use this display", NULL, 60 + (choice ? bw : 0)); ui_switch(UI_ID(ENABLE, 0), right - 38, y + 14, d->enabled, 0); hit_enable = place(right - 42, y + 10, 46, 30);
        if (choice) { ui_button(UI_ID(MAIN, 0), right - 54 - bw, y + 10, bw, 30, "Make it the main display", 0, 0); hit_main = place(right - 54 - bw, y + 10, bw, 30); }
        y += SET_ROW;
        if (d->enabled) {
            const struct display* p = NULL; for (int i = 0; i < count; i++) if (displays[i].primary) p = &displays[i];
            char mirror_label[64]; snprintf(mirror_label, sizeof(mirror_label), "Same as %s", p ? p->name : "main"); const char* labels[2] = {"More space", mirror_label};
            LINE(); set_row(x, y, w, SET_ROW, "Shows", NULL, 320); hit_use = place(right - 300, y + 10, 300, 30); ui_segments(UI_ID(USE, 0), hit_use.x, hit_use.y, hit_use.w, 30, labels, 2, d->mirror[0] ? 1 : 0); y += SET_ROW;
        }
    }
    if (d->enabled) {
        char mode[64]; int k = mode_index(d); snprintf(mode, sizeof(mode), "%d \xC3\x97 %d", d->mode_w, d->mode_h); bool several = d->mode_count > 1;
        LINE(); set_row(x, y, w, SET_ROW, "Resolution", k >= 0 && d->modes[k].preferred ? "The best one for this display" : NULL, 290);
        hit_res_prev = place(right - 278, y + 10, 30, 30); hit_res_next = place(right - 30, y + 10, 30, 30); draw_popup(UI_ID(MODE, 0), right - 242, y + 10, 206, mode);
        ui_icon_button(UI_ID(PREV, 0), hit_res_prev.x, y + 10, 30, G_MINUS, several ? 0 : UI_OFF, "Next smaller mode"); ui_icon_button(UI_ID(NEXT, 0), hit_res_next.x, y + 10, 30, G_PLUS, several ? 0 : UI_OFF, "Next larger mode"); y += SET_ROW;
        LINE(); set_row(x, y, w, SET_ROW, "Refresh rate", NULL, 220); snprintf(mode, sizeof(mode), "%d Hz", d->refresh); if (n > 1) draw_popup(UI_ID(RATE, 0), right - 120, y + 10, 120, mode); else ui_txt_r(right, y + 25, mode, 14, 0, UI_SUB); y += SET_ROW;
        static const char* const scales[SCALES] = {"100%", "125%", "150%", "175%", "200%", "300%"}; int now = -1; for (int i = 0; i < SCALES; i++) if (SCALE_VALUES[i] == d->scale) now = i;
        int sw = w > 560 ? 348 : 300; LINE(); set_row(x, y, w, SET_ROW, "Scale", "Size of text and controls", sw + 4); hit_scale = place(right - sw, y + 10, sw, 30); ui_segments(UI_ID(SCALE, 0), hit_scale.x, hit_scale.y, sw, 30, scales, SCALES, now); y += SET_ROW;
    }
#undef LINE
    if (strcmp(backend, "kms")) y = set_note(x, y + 14, w, G_INFO, UI_FAINT, "This display is driven by the firmware's picture memory: it has one resolution, and no other display can be added.");
    return y;
}
static void overlay(int x, int y, int w, int h) {   /* "keep these settings?": at the top, which the Dock never covers */
    (void)h;
    memset(&hit_keep, 0, sizeof(hit_keep)); memset(&hit_revert, 0, sizeof(hit_revert));
    if (confirm_until) {
        uint64_t now = now_ms(); int left_s = now < confirm_until ? (int)((confirm_until - now + 999) / 1000) : 0, bw = w - 48 > 560 ? 560 : w - 48, bx = x + (w - bw) / 2, by = y + 12; char text[96];
        ui_tint(bx - 4, by - 2, bw + 8, 68, 18, 0x000000, 60); ui_box(bx, by, bw, 60, 14, 0x33343B); ui_stroke(bx, by, bw, 60, 14, 40); ui_hot(UI_ID(SET_BLANK, 0), bx, by, bw, 60);
        snprintf(text, sizeof(text), "The previous ones come back in %d s", left_s); ui_txt_fit(bx + 20, by + 21, bw - 230, "Keep these display settings?", 14, 1, UI_TEXT); ui_txt_fit(bx + 20, by + 40, bw - 230, text, 12, 0, UI_SUB);
        hit_revert = place(bx + bw - 200, by + 14, 90, 32); hit_keep = place(bx + bw - 104, by + 14, 90, 32); ui_button(UI_ID(REVERT, 0), hit_revert.x, hit_revert.y, 90, 32, "Go back", 0, 0); ui_button(UI_ID(KEEP, 0), hit_keep.x, hit_keep.y, 90, 32, "Keep", 0, UI_PRIMARY);
    }
    if (count) report();
}
static void report(void) {   /* window-local control rectangles (tests drive the page by them) */
    const struct display* d = &displays[selected]; char controls[512]; static char reported[512];
    snprintf(controls, sizeof(controls), "[64] SETTINGS CONTROLS %s main=%d,%d,%d,%d enable=%d,%d,%d,%d use=%d,%d,%d,%d prev=%d,%d,%d,%d next=%d,%d,%d,%d scale=%d,%d,%d,%d keep=%d,%d,%d,%d revert=%d,%d,%d,%d select=%d,%d,%d,%d\n",
             d->name, hit_main.x, hit_main.y, hit_main.w, hit_main.h, hit_enable.x, hit_enable.y, hit_enable.w, hit_enable.h, hit_use.x, hit_use.y, hit_use.w, hit_use.h,
             hit_res_prev.x, hit_res_prev.y, hit_res_prev.w, hit_res_prev.h, hit_res_next.x, hit_res_next.y, hit_res_next.w, hit_res_next.h,
             hit_scale.x, hit_scale.y, hit_scale.w, hit_scale.h, hit_keep.x, hit_keep.y, hit_keep.w, hit_keep.h, hit_revert.x, hit_revert.y, hit_revert.w, hit_revert.h,
             hit_select.x, hit_select.y, hit_select.w, hit_select.h);
    if (strcmp(controls, reported)) { strcpy(reported, controls); fputs(controls, stdout); fflush(stdout); }
}
static void set_scale(struct display* d, int percent) {   /* the logical size the desktop will give it */
    d->scale = percent; d->w = (int)((int64_t)d->mode_w * 100 / percent); d->h = (int)((int64_t)d->mode_h * 100 / percent);
}
/* After d changed size from old_w x old_h: displays that touched its right or bottom edge keep touching it. */
static void reflow(struct display* d, int old_w, int old_h) {
    for (int i = 0; i < count; i++) {
        struct display* o = &displays[i]; if (o == d || !o->enabled || o->mirror[0]) continue;
        if (o->x == d->x + old_w) o->x = d->x + d->w;
        if (o->y == d->y + old_h) o->y = d->y + d->h;
    }
}
static void use_mode(struct display* d, int k) {
    if (k < 0 || k >= d->mode_count || k == mode_index(d)) return;
    snapshot(); int old_w = d->w, old_h = d->h;
    d->mode_w = d->modes[k].w; d->mode_h = d->modes[k].h; d->refresh = d->modes[k].refresh;
    set_scale(d, d->scale >= 100 ? d->scale : 100);
    reflow(d, old_w, old_h);
    apply(true);
}
static void step_mode(struct display* d, int direction) { int k = mode_index(d), to = k < 0 ? 0 : k + direction; if (to >= 0 && to < d->mode_count) use_mode(d, to); }
static void pick_mode(int id) { if (count) use_mode(&displays[selected], id - 1); }
static void keep(void) { confirm_until = 0; settings_message("Display settings kept"); printf("[64] SETTINGS DISPLAYS KEPT\n"); fflush(stdout); }
static void to_the_right(struct display* d) {   /* of everything else */
    int right = 0; for (int i = 0; i < count; i++) if (&displays[i] != d && displays[i].enabled && !displays[i].mirror[0] && displays[i].x + displays[i].w > right) right = displays[i].x + displays[i].w;
    d->x = right; d->y = 0;
}
static void click(int id, int x, int y) {
    (void)x; (void)y; struct display* d = count ? &displays[selected] : NULL; int index = UI_INDEX(id); if (!d) return;
    struct ui_item items[MODES]; static char labels[MODES][40]; int n = 0, k = mode_index(d);
    switch (UI_KIND(id)) {
    case KEEP: keep(); break;
    case REVERT: revert(); break;
    case SELECT: case DISPLAY: selected = index; settings_redraw(); break;
    case MAIN: snapshot(); for (int i = 0; i < count; i++) displays[i].primary = i == selected; apply(false); break;
    case ENABLE:
        snapshot(); d->enabled = !d->enabled; d->mirror[0] = 0;
        if (d->enabled) { to_the_right(d); if (!d->mode_w && d->mode_count) { d->mode_w = d->modes[0].w; d->mode_h = d->modes[0].h; d->refresh = d->modes[0].refresh; } }
        apply(false); break;
    case USE:
        if ((index == 1) == (d->mirror[0] != 0)) break;
        snapshot();
        if (index) { for (int i = 0; i < count; i++) if (displays[i].primary) snprintf(d->mirror, sizeof(d->mirror), "%s", displays[i].name); } else { d->mirror[0] = 0; to_the_right(d); }
        apply(false); break;
    case PREV: step_mode(d, 1); break;    /* the list is largest first */
    case NEXT: step_mode(d, -1); break;
    case MODE:   /* one line per size: its best rate, or the present one */
        for (int i = 0; i < d->mode_count && n < 20; i++) {
            if (i && d->modes[i].w == d->modes[i - 1].w && d->modes[i].h == d->modes[i - 1].h) continue;
            bool now = d->modes[i].w == d->mode_w && d->modes[i].h == d->mode_h; int best = i; for (int j = i; j < d->mode_count; j++) if (d->modes[j].w == d->modes[i].w && d->modes[j].h == d->modes[i].h && d->modes[j].preferred) best = j;
            snprintf(labels[n], sizeof(labels[0]), "%d \xC3\x97 %d", d->modes[i].w, d->modes[i].h); items[n] = (struct ui_item){(now && k >= 0 ? k : best) + 1, labels[n], now ? G_CHECK : 0, 0, d->modes[best].preferred ? "best" : NULL}; n++;
        }
        ui_menu(hit_res_prev.x + 36, hit_res_prev.y + 34, items, n, pick_mode); break;
    case RATE: { int list[MODES], many = rates(d, list, 20); for (; n < many; n++) { snprintf(labels[n], sizeof(labels[0]), "%d Hz", d->modes[list[n]].refresh); items[n] = (struct ui_item){list[n] + 1, labels[n], d->modes[list[n]].refresh == d->refresh ? G_CHECK : 0, 0, NULL}; }
        ui_menu(x - 60, y + 14, items, n, pick_mode); break; }
    case SCALE:
        if (index < SCALES && SCALE_VALUES[index] != d->scale) { snapshot(); int old_w = d->w, old_h = d->h; set_scale(d, SCALE_VALUES[index]); reflow(d, old_w, old_h); apply(true); }
        break;
    }
}
/* Snap the dragged display edge to edge with the nearest other display, without overlapping any. */
static void snap(struct display* d, int* x, int* y) {
    long best = -1; int bx = *x, by = *y;
    for (int i = 0; i < count; i++) {
        struct display* o = &displays[i]; if (o == d || !o->enabled || o->mirror[0]) continue;
        int candidates[4][2] = {{o->x - d->w, *y}, {o->x + o->w, *y}, {*x, o->y - d->h}, {*x, o->y + o->h}};
        for (int k = 0; k < 4; k++) {
            int cx = candidates[k][0], cy = candidates[k][1];
            if (k < 2) { if (cy < o->y - d->h + 1) cy = o->y - d->h + 1; if (cy > o->y + o->h - 1) cy = o->y + o->h - 1; }
            else { if (cx < o->x - d->w + 1) cx = o->x - d->w + 1; if (cx > o->x + o->w - 1) cx = o->x + o->w - 1; }
            if (abs(cx - o->x) < 48) cx = o->x; if (abs(cy - o->y) < 48) cy = o->y;   /* align edges that are almost aligned */
            if (abs(cx + d->w - o->x - o->w) < 48) cx = o->x + o->w - d->w; if (abs(cy + d->h - o->y - o->h) < 48) cy = o->y + o->h - d->h;
            bool clash = false;
            for (int j = 0; j < count; j++) { struct display* p = &displays[j]; if (p == d || !p->enabled || p->mirror[0]) continue;
                if (cx < p->x + p->w && p->x < cx + d->w && cy < p->y + p->h && p->y < cy + d->h) clash = true; }
            if (clash) continue;
            long distance = (long)(cx - *x) * (cx - *x) + (long)(cy - *y) * (cy - *y);
            if (best < 0 || distance < best) { best = distance; bx = cx; by = cy; }
        }
    }
    *x = bx; *y = by;
}
static void drag(int x, int y, int phase) {
    if (phase == 0) {
        dragging = -1; moved = false; if (UI_KIND(ui_at(x, y)) != DISPLAY) return;
        for (int i = count - 1; i >= 0; i--) {
            struct display* e = &displays[i]; if (!e->enabled || e->mirror[0]) continue;
            int rx = origin_x + (int)(e->x * factor), ry = origin_y + (int)(e->y * factor);
            if (inside(x, y, rx, ry, (int)(e->w * factor), (int)(e->h * factor))) { dragging = i; drag_dx = x - rx; drag_dy = y - ry; drag_x = e->x; drag_y = e->y; selected = i; break; }
        }
        return;
    }
    if (dragging < 0) return;
    if (factor > 0) { drag_x = (int)((x - drag_dx - origin_x) / factor); drag_y = (int)((y - drag_dy - origin_y) / factor); }
    if (drag_x != displays[dragging].x || drag_y != displays[dragging].y) moved = true;
    if (phase == 2) {
        int index = dragging; dragging = -1;
        if (!moved) { settings_redraw(); return; }
        struct display* d = &displays[index]; int nx = drag_x, ny = drag_y; snap(d, &nx, &ny);
        if (nx == d->x && ny == d->y) { settings_redraw(); return; }
        snapshot(); d->x = nx; d->y = ny;
        printf("[64] SETTINGS DISPLAY MOVED %s x=%d y=%d\n", d->name, nx, ny); fflush(stdout);
        apply(false);
    }
    settings_redraw();
}
static bool tick(void) {
    if (!confirm_until) return false;
    if (now_ms() >= confirm_until) { revert(); return true; }
    static uint64_t last; uint64_t second = now_ms() / 1000; if (second != last) { last = second; return true; }
    return false;
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; (void)utf8; if (!confirm_until) return false;
    if (sym == XKB_KEY_Escape) revert(); else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) keep(); else return false;
    return true;
}
const struct settings_page settings_displays = {"displays", "Displays", G_DISPLAY, 0x5AA9FF, "resolution scale monitor screen refresh rate mirror arrangement", enter, leave, draw, overlay, click, drag, key, tick};
