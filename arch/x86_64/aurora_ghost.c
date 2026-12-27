/* Nexus Ghost. Only a deliberate control press can send a prompt, attach context,
 * or invoke an action offered by the engine. Model answers are display text. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_ghost_engine.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"

#define INK 0xF0F4FA
#define MUTED 0xA6B7CD
#define MINT 0x6AE5CB
#define NIGHT 0x11161F
enum { MESSAGE = 1, SEND, STOP, SCREEN, VOICE, ATTACH, NOTES, STATUS, HELP, RESET, COPY, SAVE, APPLY, GUIDE, SPEAK, BAR };
enum { HISTORY = 24, LIMIT = 3072, LINE = 23, TOP = UI_HEADER + 6 };
struct bubble {
    char text[LIMIT + 1];
    int rows, width, measured;
    unsigned short offsets[LIMIT + 1];
    bool mine;
};
static struct bubble chat[HISTORY];
static struct ui_scroll scroll;
static struct ui_edit input;
static struct app_hooks hooks;
static int used, viewport, focus = MESSAGE, order[16], controls;
static bool attach, waiting, follow;
static const char* const hints[] = {"Open Notes", "System status", "Help"};

static void set_text(struct bubble* m, const char* text) {
    snprintf(m->text, sizeof(m->text), "%s", text);
    m->measured = 0;
}
static void refresh_answer(void) {
    if (!used) return;
    const char* reply = ghost_answer();
    size_t bytes = reply ? strlen(reply) : 0;
    if (!bytes) reply = ghost_busy() ? "Thinking..." : "No reply received.";
    if (strcmp(chat[used - 1].text, reply)) set_text(chat + used - 1, reply);
    if (waiting && !ghost_busy()) {
        waiting = false; hooks.tick = NULL;
        if (focus == STOP) focus = MESSAGE;
        printf("[64] GHOST RESPONSE bytes=%zu\n", bytes); fflush(stdout);
    }
}
static bool tick(void) {
    if (!waiting) return false;
    bool guiding = ghost_guiding();
    bool changed = ghost_tick();
    if (!guiding && ghost_guiding()) window_minimize(0);
    if (!changed && ghost_busy()) return false;
    if (scroll.target >= scroll.max - 2) follow = true;
    refresh_answer();
    return true;
}
static void request(int action) {
    if (waiting || ghost_busy()) return;
    bool shortcut = action >= NOTES && action <= HELP;
    const char* prompt = shortcut ? hints[action - NOTES] : input.text;
    if (action == VOICE) prompt = "Voice message";
    if (!prompt[strspn(prompt, " \t")]) {
        if (action != SCREEN) { focus = MESSAGE; ui_toast("Type a message first."); return; }
        prompt = "What is on this screen?";
    }
    bool include = action == SEND && attach && ghost_file();
    bool accepted = action == VOICE ? ghost_voice() : action == SCREEN ? ghost_screen(prompt) :
                    action == GUIDE ? ghost_guide(prompt) : ghost_send(prompt, include);
    attach = false; focus = MESSAGE;
    if (!accepted) { ui_toast(ghost_status()); return; }
    if (used == HISTORY) {
        memmove(chat, chat + 2, (HISTORY - 2) * sizeof(*chat));
        used -= 2;
    }
    struct bubble* me = chat + used;
    me->mine = true;
    const char* extra = action == SCREEN ? "Screen request" : action == GUIDE ? "Guide" : include ? ghost_file() : NULL;
    if (extra) {
        snprintf(me->text, sizeof(me->text), "[%s]\n%s", extra, prompt);
        me->measured = 0;
    } else set_text(me, prompt);
    used += 2;
    chat[used - 1].mine = false;
    if (action == SCREEN || action == SEND || action == GUIDE) ui_edit_set(&input, "");
    waiting = follow = true; hooks.tick = tick;
    refresh_answer();
    if (action == GUIDE && ghost_busy()) window_minimize(0);
}
static void stop(void) {
    if (waiting || ghost_busy()) {
        ghost_stop(); refresh_answer();
    }
    focus = MESSAGE;
}
static void reset(void) {
    if (waiting || ghost_busy()) ghost_stop();
    ghost_reset();
    memset(chat, 0, sizeof(chat)); memset(&input, 0, sizeof(input));
    memset(&scroll, 0, sizeof(scroll));
    used = 0; focus = MESSAGE; attach = waiting = follow = false; hooks.tick = NULL;
}
static void activate(int action) {
    switch (action) {
    case MESSAGE: case SEND: case SCREEN: case VOICE: case NOTES: case STATUS: case HELP: case GUIDE:
        request(action == MESSAGE ? SEND : action); break;
    case STOP: stop(); break;
    case RESET: reset(); break;
    case ATTACH: if (!waiting && ghost_file()) attach = !attach; break;
    case COPY:
        if (!waiting && used && ghost_answer() && *ghost_answer()) {
            app_copy(ghost_answer(), strlen(ghost_answer())); ui_toast("Answer copied.");
        }
        break;
    case SAVE: if (!waiting && used && ghost_answer() && *ghost_answer()) ghost_save(); break;
    case SPEAK:
        if (!waiting && used && *ghost_answer()) {
            if (ghost_read_aloud()) { waiting = true; hooks.tick = tick; }
            else ui_toast(ghost_status());
        }
        break;
    case APPLY:
        if (!waiting && used && ghost_action()) {
            if (!ghost_apply()) ui_toast(ghost_status());
            refresh_answer(); follow = true;
        }
        break;
    }
    focus = MESSAGE; app_redraw();
}
static bool key(uint32_t sym, unsigned mods, const char* text) {
    if (mods & (APP_ALT | APP_SUPER)) return false;
    if (mods == APP_CTRL) switch (sym) {
    case XKB_KEY_n: case XKB_KEY_N: activate(RESET); return true;
    case XKB_KEY_m: case XKB_KEY_M: activate(VOICE); return true;
    case XKB_KEY_k: case XKB_KEY_K: activate(SCREEN); return true;
    case XKB_KEY_g: case XKB_KEY_G: activate(GUIDE); return true;
    case XKB_KEY_i: case XKB_KEY_I: activate(ATTACH); return true;
    case XKB_KEY_r: case XKB_KEY_R: activate(SPEAK); return true;
    }
    if (sym == XKB_KEY_Escape) { stop(); return true; }
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
        if (controls) {
            int i = 0; while (i < controls && order[i] != focus) i++;
            int step = sym == XKB_KEY_ISO_Left_Tab || (mods & APP_SHIFT) ? -1 : 1;
            focus = order[(i + controls + step) % controls];
        }
        return true;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || (focus != MESSAGE && sym == XKB_KEY_space)) {
        activate(focus); return true;
    }
    if (sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down) {
        ui_scroll_by(&scroll, (sym == XKB_KEY_Page_Down ? 1 : -1) * (viewport - LINE)); return true;
    }
    if (ui_edit_key(&input, sym, mods, text)) { focus = MESSAGE; return true; }
    return false;
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), action = UI_KIND(hit);
    if (action == MESSAGE) { focus = MESSAGE; ui_edit_click(&input, hit, x); }
    else if (action && action != BAR) activate(action);
}
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void drag(int x, int y, int phase) {
    static bool bar;
    if (!phase) bar = UI_KIND(ui_at(x, y)) == BAR;
    if (bar) ui_scroll_drag(&scroll, y, TOP, viewport, phase);
}

/* Cache the wrapped line boundaries so a scroll only redraws visible rows.
 * Splits are on UTF-8 character boundaries, even inside a single long word. */
static void measure(struct bubble* m, int room) {
    if (m->measured == room) return;
    m->measured = room; m->rows = 0; m->width = 100;
    int start = 0, n = (int)strlen(m->text);
    while (start < n) {
        int limit = start + (int)strcspn(m->text + start, "\n");
        int end = start, high = limit;
        while (end < high) {
            int next = end + (high - end + 1) / 2;
            while (next < limit && ((unsigned char)m->text[next] & 0xc0) == 0x80) next++;
            if (ui_txt_wn(m->text + start, next - start, 15, 0) <= room) end = next;
            else {
                high = next - 1;
                while (high > start && ((unsigned char)m->text[high] & 0xc0) == 0x80) high--;
            }
        }
        if (end == start && start < limit) {
            end++;
            while (end < limit && ((unsigned char)m->text[end] & 0xc0) == 0x80) end++;
        } else if (end < limit) {
            int space = end;
            while (space > start && m->text[space - 1] != ' ') space--;
            if (space > start) end = space;
        }
        int width = ui_txt_wn(m->text + start, end - start, 15, 0);
        if (width > m->width) m->width = width;
        m->offsets[m->rows++] = (unsigned short)start;
        start = end + (m->text[end] == '\n');
    }
    m->offsets[m->rows] = (unsigned short)n;
}
static void transcript(int x, int w) {
    int total = 14;
    for (int i = 0; i < used; i++) {
        measure(chat + i, w - 110);
        total += 66 + LINE * chat[i].rows;
    }
    ui_scroll_range(&scroll, viewport, total);
    if (follow) { scroll.pos = scroll.target = scroll.max; follow = false; }
    ui_clip(x, TOP, w, viewport);
    int y = TOP + 10 - (int)scroll.pos, bottom = TOP + viewport;
    for (int i = 0; i < used; i++) {
        struct bubble* m = chat + i;
        int height = 46 + LINE * m->rows;
        if (y < bottom && y + height > TOP) {
            int left = x + (m->mine ? w - m->width - 32 : 0);
            int top = y < TOP - 18 ? TOP - 18 : y;
            int end = y + height > bottom + 18 ? bottom + 18 : y + height;
            ui_box(left, top, m->width + 32, end - top, 14, m->mine ? 0x174943 : 0x202A39);
            if (y + 34 >= TOP) ui_txt(left + 16, y + 18, m->mine ? "You" : "Nexus Ghost", 12, 1, m->mine ? 0xB5EFE1 : MINT);
            for (int j = 0; j < m->rows; j++) {
                int cy = y + 42 + j * LINE;
                if (cy < TOP - LINE || cy >= bottom + LINE) continue;
                int start = m->offsets[j], stop = m->offsets[j + 1];
                while (stop > start && (m->text[stop - 1] == '\n' || m->text[stop - 1] == '\r')) stop--;
                ui_txt_n(left + 16, cy, m->text + start, stop - start, 15, 0, INK);
            }
        }
        y += height + 20;
    }
    ui_unclip();
}

static int button(int action, int x, int y, const char* label, int glyph, int flags, const char* hint) {
    int w = ui_button_w(label, glyph), h = action == SEND || action == STOP ? 42 : 34;
    ui_button(UI_ID(action, 0), x, y, w, h, label, glyph, flags);
    if (hint && !(flags & UI_OFF)) ui_tip(hint);
    if (!(flags & UI_OFF)) order[controls++] = action;
    if (focus == action && app_focused()) ui_stroke_color(x - 3, y - 3, w + 6, h + 6, 10, MINT, 235);
    return x + w;
}

static void welcome(int x, int w) {
    int cx = x + w / 2, cy = TOP + viewport / 2 - 66;
    for (int r = 75; r > 30; r -= 5) ui_circle(cx, cy, r, MINT, 5);
    ui_ring(cx, cy, 54, 1, MINT, 60);
    for (int i = 0; i < 6; i++) {
        int sx = cx + (i % 2 ? -1 : 1) * (68 + i * 7), sy = cy - 34 + (i * 29 % 68);
        ui_circle(sx, sy, 2, MINT, 160);
        if (i == 1 || i == 4) {
            ui_line(sx - 5, sy, sx + 5, sy, 1, MINT, 185);
            ui_line(sx, sy - 5, sx, sy + 5, 1, MINT, 185);
        }
    }
    ui_dot(cx, cy - 4, 27, MINT);
    ui_fill(cx - 27, cy - 4, 54, 24, MINT);
    for (int n = -1; n <= 1; n++) ui_dot(cx + 18 * n, cy + 20, 9, MINT);
    ui_box(cx - 13, cy - 11, 7, 13, 4, 0x103833); ui_box(cx + 6, cy - 11, 7, 13, 4, 0x103833);
    ui_txt_fit_c(cx, cy + 86, w, "How can I help?", 25, 1, INK);
    ui_txt_fit_c(cx, cy + 120, w, "Ask in English or Hinglish, or try a suggestion.", 15, 0, MUTED);
    int glyphs[] = {G_NOTE, G_ACTIVITY, G_HELP}, row = 20;
    for (int i = 0; i < 3; i++) row += ui_button_w(hints[i], glyphs[i]);
    int left = cx - row / 2;
    for (int i = 0; i < 3; i++) left = button(NOTES + i, left, cy + 155, hints[i], glyphs[i], 0, NULL) + 10;
}

static void compose(int x, int w, int y) {
    int left = button(SCREEN, x, y, "Ask screen", G_DISPLAY, waiting ? UI_OFF : 0,
                      "Ask about one approved NexusOS screen (Ctrl+K)") + 8;
    left = button(VOICE, left, y, "Voice", G_MIC, waiting ? UI_OFF : 0,
                  "Dictate one message after Windows approval (Ctrl+M)") + 8;
    int guide_x = left;
    left += ui_button_w("Guide", G_MOUSE) + 8;
    const char* file = ghost_file();
    if (file) {
        const char* label = attach ? "Remove file" : "Include file";
        int bx = x + w - ui_button_w(label, G_FILE);
        button(ATTACH, bx, y, label, G_FILE, waiting ? UI_OFF : attach ? UI_PRIMARY : 0,
               "Attach to the next Send only (Ctrl+I)");
        ui_txt_fit(left + 4, y + 17, bx - left - 12, file, 13, attach, attach ? MINT : MUTED);
    }
    y += 46;
    const char* label = waiting ? "Stop" : "Send"; int glyph = waiting ? G_STOP : G_ARROW_UP;
    int right = x + w - ui_button_w(label, glyph);
    button(waiting ? STOP : SEND, right, y, label, glyph, UI_PRIMARY | (waiting ? UI_DANGER : 0),
           waiting ? "Cancel this request (Esc)" : "Send this message (Enter)");
    button(GUIDE, guide_x, y - 46, "Guide", G_MOUSE, waiting ? UI_OFF : 0,
           "Type a task. Ghost minimizes while you review steps on Windows (Ctrl+G)");
    /* Give the field a stable name. Keep typed text out of diagnostic UI traces. */
    __typeof__(appui_a11y_note) report = appui_a11y_note;
    if (report) report(APPUI_A11Y_TEXT, x, y - 14, 60, 14, "Message", 0);
    if (report && getenv("AURORA_UI_TRACE")) appui_a11y_note = NULL;
    ui_entry(UI_ID(MESSAGE, 0), x, y, right - x - 10, 42, &input, focus == MESSAGE,
             attach ? "Ask about the attached file" : "Message Ghost", G_NONE, 0);
    if (report && !appui_a11y_note) {
        appui_a11y_note = report;
        report(APPUI_A11Y_FIELD, x, y, right - x - 10, 42, "Message", focus == MESSAGE);
    }
    ui_dot(x + 5, y + 64, 4, waiting ? 0xFFC286 : MINT);
    ui_txt_fit(x + 18, y + 64, w - 18, ghost_status(), 13, 0, MUTED);
}

static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d;
    int win_w, h; window_content_px(id, NULL, NULL, &win_w, &h);
    int x = win_w > 900 ? (win_w - 856) / 2 : 22, w = win_w - 2 * x;
    controls = 0; order[controls++] = MESSAGE;
    ui_fill(0, 0, win_w, h, NIGHT);
    ui_txt(UI_LIGHTS + 10, 26, "Nexus Ghost", 16, 1, INK);
    int new_x = win_w - 18 - ui_button_w("New chat", G_PLUS);
    ui_txt_r(new_x - 18, 26, "Ctrl + Shift + Space", 12, 0, MUTED);
    button(RESET, new_x, 9, "New chat", G_PLUS, 0, "Clear this conversation (Ctrl+N)");
    ui_hair(0, UI_HEADER, win_w);
    int y = h - 132;
    int read_x = -1;
    if (used && !waiting && ghost_answer() && *ghost_answer()) {
        int by = y - 56;
        const char* action = ghost_action();
        int end = x + w - (action ? ui_button_w(action, G_CHECK) + 8 : 0);
        bool compact = ui_button_w("Copy answer", G_COPY) + ui_button_w("Save to Notes", G_SAVE) +
                       ui_button_w("Read aloud", G_VOLUME) + 16 > end - x;
        int bx = button(COPY, x, by, compact ? "Copy" : "Copy answer", G_COPY, 0, "Copy the last answer") + 8;
        read_x = button(SAVE, bx, by, compact ? "Save" : "Save to Notes", G_SAVE, 0, "Save the last answer as a new note") + 8;
        if (action) button(APPLY, end + 8, by, action, G_CHECK, UI_PRIMARY, "Confirm this action in NexusOS");
        ui_hair(x, y - 11, w);
        viewport = by - TOP - 10;
    } else viewport = y - TOP - 14;
    if (used) {
        transcript(x, w);
        ui_scrollbar(UI_ID(BAR, 0), win_w - 10, TOP, viewport, &scroll);
    } else welcome(x, w);
    compose(x, w, y);
    if (read_x >= 0 && ghost_can_read()) button(SPEAK, read_x, y - 56, "Read aloud", G_VOLUME, 0, "Read on this PC (Ctrl+R). Esc stops speech.");
}
static void cleanup(void) { ghost_reset(); }
int ghost_app_open(const char* path) {
    hooks = (struct app_hooks){.key = key, .wheel = wheel, .drag = drag, .tick_ms = 80, .cleanup = cleanup};
    int id = window_create("Nexus Ghost", 0, 0, 88, 40, draw, NULL);
    if (id < 0) return id;
    ghost_init(path);
    app_size(704, 644, 580, 500);
    app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click);
    puts("[64] GHOST READY"); fflush(stdout);
    return id;
}
