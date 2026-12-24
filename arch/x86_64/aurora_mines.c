/* Minesweeper: mouse and keyboard, flags, timer, three levels, best times. The first field opened is never a mine. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

enum { CELL = 1, LEVEL, NEW };
static const struct { const char* name; int w, h, mines; } LEVELS[3] = {{"Easy", 9, 9, 10}, {"Medium", 16, 16, 40}, {"Hard", 26, 16, 85}};
#define MAX_CELLS (26 * 16)
static unsigned char mine[MAX_CELLS], opened[MAX_CELLS], flag[MAX_CELLS], around[MAX_CELLS];
static int level, w, h, left, flags, cursor = -1, blown = -1; static enum { READY, PLAYING, WON, LOST } state; static uint64_t started; static int elapsed, best[3];
static int board_x, board_y, cell;

static void best_path(char* out, size_t size) { const char* home = getenv("HOME"); snprintf(out, size, "%s/.config/aurora", home && home[0] == '/' ? home : "/home/nexus"); mkdir(out, 0700); size_t n = strlen(out); snprintf(out + n, size - n, "/minesweeper"); }
static void best_load(void) { char path[512]; best_path(path, sizeof(path)); FILE* f = fopen(path, "re"); if (f) { if (fscanf(f, "%d %d %d", &best[0], &best[1], &best[2]) != 3) memset(best, 0, sizeof(best)); fclose(f); } }
static void best_save(void) { char path[512]; best_path(path, sizeof(path)); FILE* f = fopen(path, "we"); if (f) { fprintf(f, "%d %d %d\n", best[0], best[1], best[2]); fclose(f); } }
static void fresh(int l) { level = l; w = LEVELS[l].w; h = LEVELS[l].h; left = w * h - LEVELS[l].mines; flags = elapsed = 0; blown = -1; cursor = -1; state = READY; memset(mine, 0, sizeof(mine)); memset(opened, 0, sizeof(opened)); memset(flag, 0, sizeof(flag)); memset(around, 0, sizeof(around)); }
static void each(int at, void (*run)(int)) { int x = at % w, y = at / w; for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) if ((i || j) && x + i >= 0 && x + i < w && y + j >= 0 && y + j < h) run((y + j) * w + x + i); }
static int counter; static void count_mine(int at) { counter += mine[at]; } static void count_flag(int at) { counter += flag[at]; }
static void lay(int first) {   /* the first field and its neighbours stay free */
    int n = 0; while (n < LEVELS[level].mines) { unsigned r; if (getrandom(&r, sizeof(r), 0) != sizeof(r)) r = (unsigned)rand(); int at = (int)(r % (unsigned)(w * h)); if (mine[at] || (abs(at % w - first % w) <= 1 && abs(at / w - first / w) <= 1)) continue; mine[at] = 1; n++; }
    for (int i = 0; i < w * h; i++) { counter = 0; each(i, count_mine); around[i] = (unsigned char)counter; }
}
static void finish(bool won) {
    elapsed = (int)((app_ms() - started) / 1000); state = won ? WON : LOST; if (won) { for (int i = 0; i < w * h; i++) if (mine[i]) flag[i] = 1; flags = LEVELS[level].mines; if (!best[level] || elapsed < best[level]) { best[level] = elapsed > 0 ? elapsed : 1; best_save(); } }
    printf("[64] AURORA MINESWEEPER %s level=%s seconds=%d\n", won ? "won" : "lost", LEVELS[level].name, elapsed); fflush(stdout);
}
static void open_cell(int at) {
    static int stack[MAX_CELLS * 9]; int n = 0; if (state > PLAYING || flag[at] || opened[at]) return;
    if (state == READY) { lay(at); state = PLAYING; started = app_ms(); }
    if (mine[at]) { blown = at; finish(false); return; }
    stack[n++] = at;
    while (n) { int i = stack[--n]; if (opened[i] || flag[i]) continue; opened[i] = 1; left--; if (around[i]) continue; int x = i % w, y = i / w; for (int b = -1; b <= 1; b++) for (int a = -1; a <= 1; a++) if (x + a >= 0 && x + a < w && y + b >= 0 && y + b < h && !opened[(y + b) * w + x + a] && n < MAX_CELLS * 9) stack[n++] = (y + b) * w + x + a; }
    if (!left) finish(true);
}
static void reveal(int at) {   /* an open number with all its flags set opens the rest around it */
    if (!opened[at]) { open_cell(at); return; }
    counter = 0; each(at, count_flag); if (around[at] && counter == around[at]) each(at, open_cell);
}
static void toggle(int at) { if (state > PLAYING || opened[at]) return; flag[at] = !flag[at]; flags += flag[at] ? 1 : -1; }
static const uint32_t INKS[9] = {0, 0x5AA9FF, 0x4CD07D, 0xFF6B62, 0xB48CFF, 0xFFA94D, 0x4FD1D9, 0xF2F2F5, 0xA3A6AE};
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int cw, ch; window_content_px(id, NULL, NULL, &cw, &ch); const char* names[3] = {LEVELS[0].name, LEVELS[1].name, LEVELS[2].name}; char text[80];
    ui_segments(UI_ID(LEVEL, 0), cw / 2 - 114, 11, 228, 30, names, 3, level); ui_icon_button(UI_ID(NEW, 0), cw - 44, 10, 32, G_REFRESH, 0, "New game (F2)");
    int bar = 62; ui_card(16, bar, cw - 32, 44); ui_glyph(G_FLAG, 30, bar + 13, 18, UI_RED); snprintf(text, sizeof(text), "%d", LEVELS[level].mines - flags); ui_txt(54, bar + 22, text, 16, 1, UI_TEXT);
    int seconds = state == PLAYING ? (int)((app_ms() - started) / 1000) : elapsed; snprintf(text, sizeof(text), "%d:%02d", seconds / 60, seconds % 60); int tw = ui_txt_w(text, 16, 1); ui_txt(cw - 30 - tw, bar + 22, text, 16, 1, UI_TEXT); ui_glyph(G_TIMER, cw - 54 - tw, bar + 13, 18, UI_SUB);
    if (state == WON) ui_txt_c(cw / 2, bar + 22, "You cleared the field!", 14, 1, UI_GREEN); else if (state == LOST) ui_txt_c(cw / 2, bar + 22, "Boom. Try again?", 14, 1, UI_RED);
    else if (best[level]) { snprintf(text, sizeof(text), "Best %d:%02d", best[level] / 60, best[level] % 60); ui_txt_c(cw / 2, bar + 22, text, 13, 0, UI_SUB); } else ui_txt_c(cw / 2, bar + 22, "Right click sets a flag", 13, 0, UI_FAINT);
    int top = bar + 58, room_w = cw - 32, room_h = ch - top - 16; cell = room_w / w < room_h / h ? room_w / w : room_h / h; if (cell < 12) cell = 12; if (cell > 48) cell = 48; board_x = (cw - cell * w) / 2; board_y = top + (room_h - cell * h) / 2; int gap = cell >= 26 ? 3 : 2, r = cell >= 26 ? 6 : 4;
    for (int i = 0; i < w * h; i++) {
        int x = board_x + i % w * cell, y = board_y + i / w * cell, s = cell - gap; bool end = state == LOST || state == WON; if (!end) ui_hot(UI_ID(CELL, i), x, y, cell, cell);
        if (opened[i]) { ui_box(x, y, s, s, r, 0x222328); if (around[i]) { snprintf(text, sizeof(text), "%d", around[i]); ui_txt_c(x + s / 2, y + s / 2, text, cell * 52 / 100, 1, INKS[around[i]]); } }
        else {
            uint32_t base = i == blown ? 0xC9352C : ui_over(UI_ID(CELL, i)) ? 0x54576A : 0x434557; ui_grad(x, y, s, s, r, ui_shade(base, 7), ui_shade(base, -7));
            if (state == LOST && mine[i] && !flag[i]) ui_glyph(G_BOMB, x + (s - cell * 6 / 10) / 2, y + (s - cell * 6 / 10) / 2, cell * 6 / 10, i == blown ? 0xFFFFFF : 0xD0D2DA);
            else if (flag[i]) { ui_glyph(G_FLAG, x + (s - cell * 6 / 10) / 2, y + (s - cell * 6 / 10) / 2, cell * 6 / 10, state == LOST && !mine[i] ? UI_FAINT : 0xFF6B62); }
        }
        if (i == cursor) ui_stroke_color(x - 1, y - 1, s + 2, s + 2, r + 1, ui_accent, 255);
    }
}
static void pick_level(int l) { fresh(l); static const int sizes[3][2] = {{460, 580}, {560, 690}, {880, 670}}; app_resize(sizes[l][0], sizes[l][1]); }
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit); if (UI_KIND(hit) == LEVEL) { pick_level(i); return; }
    if (UI_KIND(hit) == NEW || state == WON || state == LOST) { if (hit || y > 110) fresh(level); return; }
    if (UI_KIND(hit) == CELL) { cursor = -1; reveal(i); }
}
static void context(int x, int y) { int hit = ui_at(x, y); if (UI_KIND(hit) == CELL) toggle(UI_INDEX(hit)); }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; if (sym == XKB_KEY_F2 || utf8[0] == 'n' || utf8[0] == 'r') { fresh(level); return true; }
    if (utf8[0] >= '1' && utf8[0] <= '3') { pick_level(utf8[0] - '1'); return true; }
    if (cursor < 0) cursor = w * (h / 2) + w / 2;
    if (sym == XKB_KEY_Left && cursor % w) cursor--; else if (sym == XKB_KEY_Right && cursor % w < w - 1) cursor++; else if (sym == XKB_KEY_Up && cursor >= w) cursor -= w; else if (sym == XKB_KEY_Down && cursor < w * (h - 1)) cursor += w;
    else if (sym == XKB_KEY_space || sym == XKB_KEY_Return) { if (state > PLAYING) fresh(level); else reveal(cursor); } else if (utf8[0] == 'f') toggle(cursor);
    return true;
}
static bool tick(void) { static int shown; int now = state == PLAYING ? (int)((app_ms() - started) / 1000) : -1; bool changed = now != shown; shown = now; return changed; }
int mines_app_open(void) {
    static const struct app_hooks hooks = {.key = key, .context = context, .tick = tick, .tick_ms = 200}; fresh(0); best_load();
    int id = window_create("Minesweeper", 0, 0, 60, 36, draw, NULL); if (id < 0) return id;
    app_size(460, 580, 400, 420); app_unified(52); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
