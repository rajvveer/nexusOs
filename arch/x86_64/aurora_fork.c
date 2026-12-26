/* Nexus Fork: open the files selected for this copy as text, including scripts.
 * The launcher writes the display metadata, never commands, to /nexus/fork.txt. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_ui.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"

#define PROJECT "/home/nexus/Project"
enum { MAX_FILES = 24, LEAF = 48, ROW = 48 };
enum { LIST = 1, EDIT, FILES, TERMINAL, GHOST, BAR, TITLE, CHAPTER };
static char metadata[81 + 49 + MAX_FILES * (LEAF + 1) + 1];
static const char *title, *chapter, *names[MAX_FILES];
static int count, selected, focus = LIST, list_y, list_h;
static struct ui_scroll scroll;

static bool load_project(void) {
    FILE* f = fopen("/nexus/fork.txt", "re");
    if (!f) return false;
    size_t n = fread(metadata, 1, sizeof(metadata), f);
    bool valid = !ferror(f) && n && n < sizeof(metadata) && metadata[n - 1] == '\n';
    fclose(f);
    if (!valid) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = metadata[i];
        if ((c < 32 && c != '\n') || c == 127) return false;
    }
    char* next = metadata;
    title = strsep(&next, "\n"); chapter = strsep(&next, "\n");
    if (!*title || strlen(title) > 80 || !chapter || strlen(chapter) > 48) return false;
    static const char allowed[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
    while (next && *next) {
        const char* name = strsep(&next, "\n");
        if (count == MAX_FILES || !*name || *name == '.' || *name == '-' ||
            strlen(name) > LEAF || name[strspn(name, allowed)] || !strchr(name, '.')) return false;
        for (int i = 0; i < count; i++) if (!strcasecmp(name, names[i])) return false;
        names[count++] = name;
    }
    return count > 0;
}

static void launch(int action) {
    static uint64_t unlock;
    uint64_t now = app_ms();
    if (now < unlock || !count) return;
    struct stat st;
    if (lstat(PROJECT, &st) || !S_ISDIR(st.st_mode)) { ui_toast("The Project folder is unavailable."); return; }
    const char *app, *argument = PROJECT;
    char path[sizeof(PROJECT) + LEAF + 1];
    if (action == EDIT || action == LIST || action == GHOST) {
        snprintf(path, sizeof(path), PROJECT "/%s", names[selected]);
        if (lstat(path, &st) || !S_ISREG(st.st_mode)) { ui_toast("This file is missing or has moved."); return; }
        app = action == GHOST ? "ghost" : "notes"; argument = path;
    } else if (action == FILES) app = "files";
    else if (action == TERMINAL) app = "shell";
    else return;
    unlock = now + 350;
    if (!app_start_aurora(app, argument)) ui_toastf("Cannot open the app. %s", strerror(errno));
}

static void select_row(int index) {
    focus = LIST;
    selected = index < 0 ? 0 : index >= count ? count - 1 : index;
    ui_scroll_show(&scroll, selected * ROW, (selected + 1) * ROW);
}

static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)utf8;
    if (!count || (mods & (APP_CTRL | APP_ALT | APP_SUPER))) return false;
    switch (sym) {
    case XKB_KEY_Up: select_row(selected - 1); break;
    case XKB_KEY_Down: select_row(selected + 1); break;
    case XKB_KEY_Home: select_row(0); break;
    case XKB_KEY_End: select_row(count - 1); break;
    case XKB_KEY_Page_Up: select_row(selected - list_h / ROW); break;
    case XKB_KEY_Page_Down: select_row(selected + list_h / ROW); break;
    case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab:
        if (sym == XKB_KEY_ISO_Left_Tab || (mods & APP_SHIFT)) focus = focus == LIST ? GHOST : focus - 1;
        else focus = focus == GHOST ? LIST : focus + 1;
        if (focus == LIST) select_row(selected);
        break;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space: launch(focus); break;
    default: return false;
    }
    app_redraw(); return true;
}

static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), action = UI_KIND(hit);
    if (!count) return;
    if (action == LIST) {
        select_row(UI_INDEX(hit));
        if (app_clicks() == 2) launch(LIST);
    } else if (action == FILES || action == TERMINAL || action == EDIT || action == GHOST) {
        focus = action; launch(action);
    }
}
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void drag(int x, int y, int phase) {
    static bool bar;
    if (!phase) bar = UI_KIND(ui_at(x, y)) == BAR;
    if (bar) ui_scroll_drag(&scroll, y, list_y, list_h, phase);
}

#define MINT 0x6AE5CB
#define MUTED 0xA6B7CD
static void branch(int x, int y) {
    for (int i = -2; i <= 6; i++)
        for (int j = -1; j <= 4; j++) ui_circle(x + i * 16, y + j * 16, 1, MINT, 58);
    ui_line(x, y, x, y + 60, 4, MINT, 255);
    ui_line(x, y + 42, x + 48, y + 24, 4, MINT, 255);
    ui_line(x + 48, y + 24, x + 48, y, 4, MINT, 255);
    for (int i = 0; i < 3; i++) {
        int cx = x + (i == 2 ? 48 : 0), cy = y + (i == 0 ? 60 : 0);
        ui_circle(cx, cy, 18, MINT, 20); ui_dot(cx, cy, 10, MINT); ui_dot(cx, cy, 6, 0x143F47);
    }
}

static void banner(int x, int y, int w) {
    bool wide = w >= 590;
    ui_grad(x, y, w, 124, 14, 0x203B51, 0x143039);
    ui_stroke_color(x, y, w, 124, 14, MINT, 42);
    if (wide) branch(x + w - 118, y + 31);
    int room = wide ? w - 184 : w - 44;
    x += 22;
    ui_glyph(*chapter ? G_CLOCK : G_LAYERS, x, y + 18, 18, MINT);
    const char* label = *chapter ? chapter : "Local project";
    ui_txt_fit(x + 24, y + 27, room - 24, label, 14, 1, MINT);
    ui_hot(UI_ID(CHAPTER, 0), x, y + 15, room, 24); ui_tip(label);
    ui_txt_fit(x, y + 62, room, title, wide ? 26 : 22, 1, 0xF0F4FA);
    ui_hot(UI_ID(TITLE, 0), x, y + 42, room, 40); ui_tip(title);
    ui_txt_fit(x, y + 97, room, "Changes stay in this copy. Review code before you run it.", 13, 0, 0xBDD3E4);
}

static void button(int action, int right, int y, const char* label, int glyph) {
    int w = ui_button_w(label, glyph);
    ui_button(UI_ID(action, 0), right - w, y, w, 32, label, glyph, action == EDIT ? UI_PRIMARY : 0);
    if (focus == action && app_focused()) ui_stroke_color(right - w - 3, y - 3, w + 6, 38, 10, MINT, 220);
    ui_tip(action == GHOST ? "Ask about this file. Choose Include file before sending." : action == EDIT ? "Open the selected file as text" : PROJECT);
}

static void draw_list(int x, int y, int w, int h) {
    list_y = y + 6; list_h = h - 12;
    ui_scroll_range(&scroll, list_h, count * ROW);
    ui_card(x, y, w, h);
    int width = w - (scroll.max ? 21 : 12);
    ui_clip(x + 6, list_y, width, list_h);
    for (int i = 0; i < count; i++) {
        int top = list_y + ROW * i - (int)scroll.pos;
        if (top + ROW <= list_y || top >= list_y + list_h) continue;
        int hit = UI_ID(LIST, i); bool on = i == selected;
        ui_row(hit, x + 6, top + 1, width, ROW - 2, on);
        ui_tip(names[i]);
        if (on && focus == LIST && app_focused()) ui_stroke_color(x + 6, top + 1, width, ROW - 2, 7, MINT, 220);
        ui_glyph(G_TEXT, x + 20, top + 13, 22, on ? 0xFFFFFF : MINT);
        ui_txt_fit(x + 54, top + ROW / 2, width - 92, names[i], 15, on, on ? 0xFFFFFF : UI_TEXT);
        if (on) ui_glyph(G_CHECK, x + width - 28, top + 14, 20, 0xFFFFFF);
    }
    ui_unclip();
    ui_scrollbar(UI_ID(BAR, 0), x + w - 12, list_y, list_h, &scroll);
}

static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d;
    int w, h; window_content_px(id, NULL, NULL, &w, &h);
    ui_fill(0, 0, w, h, 0x11161F);
    ui_txt(UI_LIGHTS + 9, 26, "Nexus Fork", 16, 1, 0xF0F4FA);
    if (!count) {
        ui_empty(w / 2, h / 2, G_WARN, "Project unavailable", "Import the project again in the Windows launcher.");
        return;
    }
    button(TERMINAL, w - 18, 10, "Terminal", G_TERMINAL);
    button(FILES, w - 26 - ui_button_w("Terminal", G_TERMINAL), 10, "Files", G_FOLDER);
    int x = w > 980 ? (w - 940) / 2 : 20, width = w - x * 2;
    banner(x, UI_HEADER + 6, width);
    ui_txt(x, 213, "Project files", 17, 1, UI_TEXT);
    if (width > 660) ui_txt(x + 140, 214, PROJECT, 13, 0, MUTED);
    button(GHOST, x + width - ui_button_w("Edit in Notes", G_PENCIL) - 9, 197, "Ask Ghost", G_LAYERS);
    button(EDIT, x + width, 197, "Edit in Notes", G_PENCIL);
    int panel = h - 338;
    if (panel > count * ROW + 12) panel = count * ROW + 12;
    draw_list(x, 242, width, panel);
    int tip = 242 + panel + 16;
    ui_glyph(G_RESTORE, x + 3, tip + 1, 20, MINT);
    ui_txt_fit(x + 32, tip + 11, width - 36, "Save in Notes with Ctrl+S, then shut down NexusOS.", 14, 1, UI_TEXT);
    ui_para(x + 32, tip + 27, width - 36, "Use the Windows launcher to create a checkpoint or share selected files.", 13, 20, MUTED, 2);
}

int fork_app_open(void) {
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag};
    int id = window_create("Nexus Fork", 0, 0, 95, 28, draw, NULL);
    if (id < 0) return id;
    if (!load_project()) { count = 0; fputs("[64] FORK project unavailable\n", stderr); }
    else { puts("[64] FORK READY"); fflush(stdout); }
    int rows = count < 2 ? 2 : count > 6 ? 6 : count;
    app_size(760, 350 + ROW * rows, 460, 410);
    app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click);
    return id;
}
