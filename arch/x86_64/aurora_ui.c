/* Aurora application toolkit (aurora_ui.h): icons, text, controls, scrolling and the overlays of the built-in applications. */
#define _GNU_SOURCE
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_ui.h"
#include "aurora_host.h"
#include "aurora_text.h"
#include "aurora_graphics.h"
#include "../../kernel/macui.h"
#include "../../kernel/appui.h"
#include "../../kernel/framebuffer.h"

uint32_t ui_accent = UI_BLUE;
void ui_theme_load(void) {
    char path[512], line[128]; const char* config = getenv("XDG_CONFIG_HOME"); const char* home = getenv("HOME"); unsigned rgb = UI_BLUE;
    if (config && config[0] == '/') snprintf(path, sizeof(path), "%s/aurora/appearance.conf", config);
    else snprintf(path, sizeof(path), "%s/.config/aurora/appearance.conf", home && home[0] == '/' ? home : "/home/nexus");
    FILE* f = fopen(path, "re"); ui_accent = UI_BLUE; if (!f) return;
    while (fgets(line, sizeof(line), f)) if (sscanf(line, "accent=#%06x", &rgb) == 1) ui_accent = rgb & 0xFFFFFF;
    fclose(f);
}

/* ---- the canvas in physical pixels ---- */
static uint32_t* canvas; static int cw, ch, lw, lh, scale = 120;
static bool canvas_get(void) {
    canvas = fb_get_backbuffer(); aurora_canvas_physical(&cw, &ch); scale = aurora_canvas_scale(); lw = (int)fb_get_width(); lh = (int)fb_get_height();
    return canvas != NULL && cw > 0 && ch > 0;
}
static int px_edge(int v, int span, int physical) {   /* the same rounding as macui's shapes */
    if (scale == 120) return v;
    if (v >= span) return physical + (v - span) * scale / 120;
    return v >= 0 ? v * scale / 120 : -((-v * scale + 119) / 120);
}
#define PX(v) px_edge((v), lw, cw)
#define PY(v) px_edge((v), lh, ch)
static inline uint32_t mix(uint32_t d, uint32_t s, unsigned a) {   /* a 0..256 */
    return ((((s & 0xFF00FF) * a + (d & 0xFF00FF) * (256 - a)) >> 8) & 0xFF00FF) | ((((s & 0x00FF00) * a + (d & 0x00FF00) * (256 - a)) >> 8) & 0x00FF00);
}
uint32_t ui_shade(uint32_t c, int percent) {
    return percent >= 0 ? mix(c, 0xFFFFFF, (unsigned)(percent * 256 / 100)) : mix(c, 0, (unsigned)(-percent * 256 / 100));
}

/* ---- icons ----
 * M x y  L x y  H x  V y  C x1 y1 x2 y2 x y  Q x1 y1 x y  Z   path; O x y r circle; A x y r from to arc (degrees, clockwise);
 * R x y w h r rounded rectangle; D x y dot. A leading ! fills the path instead of stroking it. */
static const char* const GLYPHS[G_COUNT] = {
    [G_LEFT] = "M14.5 5.5 L8 12 L14.5 18.5", [G_RIGHT] = "M9.5 5.5 L16 12 L9.5 18.5", [G_UP] = "M5.5 14.5 L12 8 L18.5 14.5", [G_DOWN] = "M5.5 9.5 L12 16 L18.5 9.5",
    [G_ARROW_LEFT] = "M20 12 H4.5 M11 5.5 L4.5 12 L11 18.5", [G_ARROW_RIGHT] = "M4 12 H19.5 M13 5.5 L19.5 12 L13 18.5",
    [G_ARROW_UP] = "M12 20 V4.5 M5.5 11 L12 4.5 L18.5 11", [G_ARROW_DOWN] = "M12 4 V19.5 M5.5 13 L12 19.5 L18.5 13",
    [G_PLUS] = "M12 5 V19 M5 12 H19", [G_MINUS] = "M5 12 H19", [G_CLOSE] = "M6 6 L18 18 M18 6 L6 18", [G_CHECK] = "M4.5 12.5 L9.5 17.5 L19.5 6.5",
    [G_SEARCH] = "O10.5 10.5 6.3 M15.2 15.2 L20 20",
    [G_GEAR] = "O12 12 2.9 O12 12 6.8 M12 5 V2.8 M12 19 V21.2 M5 12 H2.8 M19 12 H21.2 M7.05 7.05 L5.5 5.5 M16.95 16.95 L18.5 18.5 M7.05 16.95 L5.5 18.5 M16.95 7.05 L18.5 5.5",
    [G_HOME] = "M3.5 11.5 L12 4 L20.5 11.5 M6 9.5 V20 H18 V9.5 M10 20 V14.5 H14 V20",
    [G_FOLDER] = "M5 5 H9.2 L11.5 7.5 H19 Q20.5 7.5 20.5 9 V17.5 Q20.5 19 19 19 H5 Q3.5 19 3.5 17.5 V6.5 Q3.5 5 5 5 Z",
    [G_FOLDER_PLUS] = "M5 5 H9.2 L11.5 7.5 H19 Q20.5 7.5 20.5 9 V17.5 Q20.5 19 19 19 H5 Q3.5 19 3.5 17.5 V6.5 Q3.5 5 5 5 Z M12 10.5 V16 M9.2 13.2 H14.8",
    [G_FILE] = "M13.5 3.5 H7 Q5.5 3.5 5.5 5 V19 Q5.5 20.5 7 20.5 H17 Q18.5 20.5 18.5 19 V8.5 Z M13.5 3.5 V8.5 H18.5",
    [G_TEXT] = "M13.5 3.5 H7 Q5.5 3.5 5.5 5 V19 Q5.5 20.5 7 20.5 H17 Q18.5 20.5 18.5 19 V8.5 Z M13.5 3.5 V8.5 H18.5 M8.7 12.7 H15.3 M8.7 16.2 H13.3",
    [G_IMAGE] = "R3.5 4.5 17 15 2.5 O8.7 9.7 1.5 M4 17 L9.5 12.5 L13 15.5 L16 12.8 L20.3 16.5",
    [G_MUSIC] = "O7 17.5 2.6 O16.6 15.5 2.6 M9.6 17.5 V6.3 L19.2 4.3 V15.5", [G_VIDEO] = "R3 6 12.5 12 2.5 M15.5 10.8 L21 7.5 V16.5 L15.5 13.2",
    [G_DOWNLOAD] = "M12 4 V15 M7 10.3 L12 15.3 L17 10.3 M4.5 19.7 H19.5", [G_UPLOAD] = "M12 15.5 V4.5 M7 9.3 L12 4.3 L17 9.3 M4.5 19.7 H19.5",
    [G_DISPLAY] = "R3 4.5 18 12.5 2 M12 17 V20 M8 20.2 H16",
    [G_TRASH] = "M4.5 6.5 H19.5 M9 6.3 V4.7 Q9 3.5 10.2 3.5 H13.8 Q15 3.5 15 4.7 V6.3 M6.3 6.5 L7.1 19 Q7.2 20.5 8.7 20.5 H15.3 Q16.8 20.5 16.9 19 L17.7 6.5 M10.3 10.5 V16.5 M13.7 10.5 V16.5",
    [G_RESTORE] = "A12 12.5 7.8 -140 150 M5.6 3.2 V7.6 H10 M12 8.7 V12.7 L14.8 14.4",
    [G_STAR] = "M12 3.4 L14.5 8.8 L20.4 9.5 L16 13.5 L17.2 19.3 L12 16.4 L6.8 19.3 L8 13.5 L3.6 9.5 L9.5 8.8 Z", [G_CLOCK] = "O12 12 8.3 M12 7.3 V12 L15.2 14",
    [G_GRID] = "R4 4 6.5 6.5 1.6 R13.5 4 6.5 6.5 1.6 R4 13.5 6.5 6.5 1.6 R13.5 13.5 6.5 6.5 1.6",
    [G_LIST] = "M9 6 H20 M9 12 H20 M9 18 H20 D4.8 6 D4.8 12 D4.8 18", [G_SORT] = "M7 5 V19 M3.5 15.5 L7 19 L10.5 15.5 M13 7 H20.5 M13 12 H18.5 M13 17 H16",
    [G_FILTER] = "M4 6.5 H20 M7 12 H17 M10 17.5 H14",
    [G_EYE] = "M2.5 12 C5.5 6.8 9 5.7 12 5.7 C15 5.7 18.5 6.8 21.5 12 C18.5 17.2 15 18.3 12 18.3 C9 18.3 5.5 17.2 2.5 12 Z O12 12 2.8",
    [G_EYE_OFF] = "M2.5 12 C5.5 6.8 9 5.7 12 5.7 C15 5.7 18.5 6.8 21.5 12 C18.5 17.2 15 18.3 12 18.3 C9 18.3 5.5 17.2 2.5 12 Z O12 12 2.8 M4.5 4 L19.5 20",
    [G_COPY] = "R8.5 8.5 11.5 11.5 2 M15.5 5.5 Q15.5 4 14 4 H5.5 Q4 4 4 5.5 V14 Q4 15.5 5.5 15.5",
    [G_CUT] = "O6.5 6.5 2.6 O6.5 17.5 2.6 M8.6 8.1 L20 17.8 M8.6 15.9 L20 6.2",
    [G_PASTE] = "M9 4.7 H7 Q5 4.7 5 6.7 V18.5 Q5 20.5 7 20.5 H17 Q19 20.5 19 18.5 V6.7 Q19 4.7 17 4.7 H15 M9 6.3 V4.5 Q9 3 10.5 3 H13.5 Q15 3 15 4.5 V6.3 Z M9 11.5 H15 M9 15.2 H13",
    [G_PENCIL] = "M4.3 19.7 L5.4 15.3 L15.7 5 Q17 3.7 18.3 5 L19 5.7 Q20.3 7 19 8.3 L8.7 18.6 Z M13.8 7 L17 10.2",
    [G_REFRESH] = "A12 12 7.8 -20 280 M18.9 3.6 V8.2 H14.3 M18.9 8.2 C17.4 5.6 14.9 4.2 12 4.2", [G_MORE] = "D5.5 12 D12 12 D18.5 12",
    [G_INFO] = "O12 12 8.5 M12 11 V16.2 D12 7.9", [G_HELP] = "O12 12 8.5 M9.4 9.8 C9.4 6.4 14.6 6.4 14.6 9.8 C14.6 11.8 12 11.7 12 13.6 D12 16.6",
    [G_WARN] = "M12 4.3 L21 19.5 H3 Z M12 10 V14 D12 16.8", [G_LOCK] = "R5 10.8 14 9.7 2.2 M8 10.8 V8 C8 2.8 16 2.8 16 8 V10.8",
    [G_USER] = "O12 8 3.8 M4.5 20 C4.5 13 19.5 13 19.5 20", [G_USERS] = "O9 8.3 3.3 M2.8 19.5 C2.8 13 15.2 13 15.2 19.5 M15 5.2 C18.6 4.8 18.6 11.6 15.2 11.2 M17.5 14 C19.8 14.6 21.2 16.5 21.2 19.5",
    [G_POWER] = "M12 3.5 V11.5 A12 13 7.6 -52 232", [G_WIFI] = "A12 19 13 -134 -46 A12 19 8.6 -134 -46 A12 19 4.3 -134 -46 D12 18.7",
    [G_CABLE] = "R9 3.5 6 5 1 R3.5 15.5 6 5 1 R14.5 15.5 6 5 1 M12 8.5 V12 M6.5 15.5 V12 H17.5 V15.5", [G_BLUETOOTH] = "M7 7.5 L17 16.5 L12 21 V3 L17 7.5 L7 16.5",
    [G_VOLUME] = "M4 9.5 H7.5 L12 5.5 V18.5 L7.5 14.5 H4 Z A12 12 4 -42 42 A12 12 7.6 -42 42", [G_MUTE] = "M4 9.5 H7.5 L12 5.5 V18.5 L7.5 14.5 H4 Z M15.7 9.7 L20.3 14.3 M20.3 9.7 L15.7 14.3",
    [G_SUN] = "O12 12 3.9 M12 2.7 V4.7 M12 19.3 V21.3 M2.7 12 H4.7 M19.3 12 H21.3 M5.4 5.4 L6.8 6.8 M17.2 17.2 L18.6 18.6 M5.4 18.6 L6.8 17.2 M17.2 6.8 L18.6 5.4",
    [G_MOON] = "M19.8 14.4 C14 16.8 7.4 11.6 9.8 4.2 C5.6 5.4 3.4 9.8 4.4 14 C6 20.4 16.2 22 19.8 14.4 Z", [G_KEYBOARD] = "R2.5 6 19 12 2.2 D6.5 10 D10.2 10 D13.8 10 D17.5 10 M8 14.3 H16",
    [G_ACCESS] = "O12 12 8.8 D12 7.4 M7.5 10.2 L12 11 L16.5 10.2 M12 11 V13.6 L9.8 17.3 M12 13.6 L14.2 17.3",
    [G_BRUSH] = "M20 4 L11.3 12.7 M9.3 12.3 C5.5 12.5 6.5 17.5 3.5 18.5 C6.5 21 12.5 19.5 11.8 14.8 C11.6 13.4 10.7 12.4 9.3 12.3 Z",
    [G_ERASER] = "M8.5 19.5 L3.9 14.9 Q3 14 3.9 13.1 L12.6 4.4 Q13.5 3.5 14.4 4.4 L19.6 9.6 Q20.5 10.5 19.6 11.4 L11.5 19.5 Z M8.3 8.7 L15.3 15.7 M11.5 19.5 H20",
    [G_BUCKET] = "M10.5 3.5 L18.7 11.7 L11.4 19 Q10.4 20 9.4 19 L3.9 13.5 Q3 12.5 3.9 11.5 L10.5 4.9 M4 12.3 H18.2 M20.5 14.5 C22.3 17.4 21.9 19.8 20.5 19.8 C19.1 19.8 18.7 17.4 20.5 14.5 Z",
    [G_PIPETTE] = "M12.8 6.8 L17.2 11.2 M14.8 8.2 L17.6 4.9 Q19 3.6 20.3 4.8 Q21.4 6.2 20 7.4 L16 9.8 M14 8 L5.5 16.5 L4.4 19.6 L7.5 18.5 L16 10", [G_LINE] = "M5 19 L19 5",
    [G_RECT] = "R4 6 16 12 1.5", [G_ELLIPSE] = "M3.5 12 C3.5 4.6 20.5 4.6 20.5 12 C20.5 19.4 3.5 19.4 3.5 12 Z",
    [G_UNDO] = "M8.5 4.7 L4.2 9 L8.5 13.3 M4.2 9 H14.5 C21.3 9 21.3 18.5 14.5 18.5 H9", [G_REDO] = "M15.5 4.7 L19.8 9 L15.5 13.3 M19.8 9 H9.5 C2.7 9 2.7 18.5 9.5 18.5 H15",
    [G_SAVE] = "M5.5 4 H16 L20 8 V18.5 Q20 20 18.5 20 H5.5 Q4 20 4 18.5 V5.5 Q4 4 5.5 4 Z M8 4 V8.5 H14.5 V4 M7.5 20 V13.5 H16.5 V20",
    [G_ZOOM_IN] = "O10.5 10.5 6.3 M15.2 15.2 L20 20 M10.5 7.8 V13.2 M7.8 10.5 H13.2", [G_ZOOM_OUT] = "O10.5 10.5 6.3 M15.2 15.2 L20 20 M7.8 10.5 H13.2",
    [G_ROTATE] = "A11.5 13 7.3 -30 270 M11.5 2.8 L14.8 5.7 L11.5 8.6", [G_FIT] = "M4 9 V5.5 Q4 4 5.5 4 H9 M15 4 H18.5 Q20 4 20 5.5 V9 M20 15 V18.5 Q20 20 18.5 20 H15 M9 20 H5.5 Q4 20 4 18.5 V15",
    [G_PLAY] = "!M7.5 4.8 L19 12 L7.5 19.2 Z", [G_PAUSE] = "!M7 5 H10.2 V19 H7 Z M13.8 5 H17 V19 H13.8 Z", [G_STOP] = "!M6.5 6.5 H17.5 V17.5 H6.5 Z",
    [G_NEXT] = "!M5.5 5.5 L15 12 L5.5 18.5 Z M16 5.5 H18.3 V18.5 H16 Z", [G_PREV] = "!M18.5 5.5 L9 12 L18.5 18.5 Z M8 5.5 H5.7 V18.5 H8 Z",
    [G_FULLSCREEN] = "M14 4 H20 V10 M20 4 L13.5 10.5 M10 20 H4 V14 M4 20 L10.5 13.5", [G_TERMINAL] = "R3 4.5 18 15 2.5 M7 9.5 L10 12.2 L7 15 M12.5 15.2 H16.5",
    [G_CPU] = "R6.5 6.5 11 11 1.8 R10 10 4 4 0.6 M9.5 3.5 V6.5 M14.5 3.5 V6.5 M9.5 17.5 V20.5 M14.5 17.5 V20.5 M3.5 9.5 H6.5 M3.5 14.5 H6.5 M17.5 9.5 H20.5 M17.5 14.5 H20.5",
    [G_MEMORY] = "R3 7 18 9 1.6 M7.5 10 V13 M12 10 V13 M16.5 10 V13 M6 16 V18.5 M10 16 V18.5 M14 16 V18.5 M18 16 V18.5",
    [G_DISK] = "M4.2 13 L6.8 6 Q7.2 5 8.3 5 H15.7 Q16.8 5 17.2 6 L19.8 13 M5.5 12.8 H18.5 Q20 12.8 20 14.3 V17.5 Q20 19 18.5 19 H5.5 Q4 19 4 17.5 V14.3 Q4 12.8 5.5 12.8 D16.6 15.9",
    [G_ACTIVITY] = "M2.8 12 H7 L10 4.8 L14 19.2 L17 12 H21.2", [G_CALENDAR] = "R4 5.3 16 14.9 2.2 M4 10 H20 M8.5 3.3 V7 M15.5 3.3 V7",
    [G_BELL] = "M5.8 16.5 C7.6 14.5 6.3 4.3 12 4.3 C17.7 4.3 16.4 14.5 18.2 16.5 Z M10 19.3 C10.5 20.8 13.5 20.8 14 19.3",
    [G_BELL_OFF] = "M5.8 16.5 C7.6 14.5 6.3 4.3 12 4.3 C17.7 4.3 16.4 14.5 18.2 16.5 Z M10 19.3 C10.5 20.8 13.5 20.8 14 19.3 M4 4 L20 20",
    [G_PACKAGE] = "M12 3.5 L19.5 7.7 V16.3 L12 20.5 L4.5 16.3 V7.7 Z M4.5 7.7 L12 12 L19.5 7.7 M12 12 V20.5", [G_ARCHIVE] = "R3.5 4.5 17 4.5 1.2 M5 9 V18 Q5 19.5 6.5 19.5 H17.5 Q19 19.5 19 18 V9 M10 13 H14",
    [G_OPEN] = "M13.5 4 H20 V10.5 M20 4 L11 13 M17.5 14 V18 Q17.5 19.5 16 19.5 H6 Q4.5 19.5 4.5 18 V8 Q4.5 6.5 6 6.5 H10",
    [G_FLAG] = "M6 21 V4 M6 4.6 C10 2.6 13 7 18.5 5 V13.6 C13 15.6 10 11.2 6 13.2", [G_BOMB] = "O10.5 14 6.5 M15.2 9.4 L17 7.6 C18 6.5 18.5 5 20.5 5",
    [G_BACKSPACE] = "M9 5.5 H19 Q20.5 5.5 20.5 7 V17 Q20.5 18.5 19 18.5 H9 L3.5 12 Z M11.5 9.5 L16.5 14.5 M16.5 9.5 L11.5 14.5", [G_SIDEBAR] = "R3.5 4.5 17 15 2.5 M9.5 4.5 V19.5",
    [G_WINDOWS] = "!M4 4 H11.3 V11.3 H4 Z M12.7 4 H20 V11.3 H12.7 Z M4 12.7 H11.3 V20 H4 Z M12.7 12.7 H20 V20 H12.7 Z",
    [G_PALETTE] = "M12 3.8 C7 3.8 3.5 7.5 3.5 12 C3.5 16.5 7 20.2 12 20.2 C14 20.2 14 18.5 13.3 17.5 C12.5 16 13.5 15 15 15 H17.5 C19.5 15 20.5 13.5 20.5 12 C20.5 7 17 3.8 12 3.8 Z D7.7 11.3 D10.6 7.8 D15.4 8.4",
    [G_MIC] = "R9 3.5 6 10.5 3 M5.5 11.5 C5.5 19.5 18.5 19.5 18.5 11.5 M12 17.6 V20.7", [G_TIMER] = "O12 13.3 7.2 M12 9.3 V13.3 M9.5 3.3 H14.5",
    [G_LAYERS] = "M12 3.8 L20.5 8.3 L12 12.8 L3.5 8.3 Z M3.5 12.3 L12 16.8 L20.5 12.3 M3.5 16.1 L12 20.6 L20.5 16.1",
    [G_BOOK] = "M12 6.5 C9.5 4.5 6 4.5 3.5 5.5 V18.5 C6 17.5 9.5 17.5 12 19.5 C14.5 17.5 18 17.5 20.5 18.5 V5.5 C18 4.5 14.5 4.5 12 6.5 Z M12 6.5 V19.5",
    [G_COMMAND] = "M9 9 H15 V15 H9 Z O6.7 6.7 2.3 O17.3 6.7 2.3 O6.7 17.3 2.3 O17.3 17.3 2.3", [G_CIRCLE] = "O12 12 8.3", [G_CHECK_CIRCLE] = "O12 12 8.5 M8.2 12.3 L11 15 L15.9 9.6",
    [G_EJECT] = "!M12 5 L19.5 14 H4.5 Z M4.5 16.6 H19.5 V19 H4.5 Z", [G_PHONE] = "R7 2.8 10 18.4 2.2 M10.8 18.2 H13.2", [G_SHIELD] = "M12 3.3 L19 6 V11.5 C19 16 16 19 12 20.8 C8 19 5 16 5 11.5 V6 Z M9 11.8 L11.3 14.1 L15.3 9.8",
    [G_LINK] = "M10 14 C8 12 8 10.5 9.8 8.7 L12.6 5.9 C14.6 3.9 16.8 3.9 18.4 5.5 C20 7.1 20 9.4 18 11.4 L16.4 13 M14 10 C16 12 16 13.5 14.2 15.3 L11.4 18.1 C9.4 20.1 7.2 20.1 5.6 18.5 C4 16.9 4 14.6 6 12.6 L7.6 11",
    [G_MOUSE] = "R7 3.5 10 17 5 M12 7.3 V10.5", [G_LOGOUT] = "M10 4 H6.5 Q5 4 5 5.5 V18.5 Q5 20 6.5 20 H10 M10 12 H20 M16 7.8 L20.2 12 L16 16.2",
    [G_NOTE] = "M14 20 H6 Q4 20 4 18 V6 Q4 4 6 4 H18 Q20 4 20 6 V14 Z M14 20 V16 Q14 14 16 14 H20 M8 8.8 H16 M8 12.5 H12", [G_PIN] = "M12 15 V20.5 M8 4 H16 M9.3 4 V9.5 L6.5 13 V15 H17.5 V13 L14.7 9.5 V4",
    [G_GAME] = "M7.5 7.5 H16.5 C20 7.5 21 11 21 14.5 C21 18.5 18 18.5 16.3 15.8 H7.7 C6 18.5 3 18.5 3 14.5 C3 11 4 7.5 7.5 7.5 Z M8.3 9.8 V13.2 M6.6 11.5 H10 D15 10.6 D17 12.6",
    [G_TYPE] = "M5.5 7.5 V5 H18.5 V7.5 M12 5 V19 M9 19 H15",
    [G_GLOBE] = "O12 12 8.5 M3.5 12 H20.5 M12 3.5 C7 8.5 7 15.5 12 20.5 C17 15.5 17 8.5 12 3.5",
};
#define SEGMENTS 512
struct outline { float x0[SEGMENTS], y0[SEGMENTS], x1[SEGMENTS], y1[SEGMENTS]; int n; float dx[16], dy[16]; int dots; };
static void segment(struct outline* o, float ax, float ay, float bx, float by) { if (o->n < SEGMENTS) { o->x0[o->n] = ax; o->y0[o->n] = ay; o->x1[o->n] = bx; o->y1[o->n] = by; o->n++; } }
static void arc(struct outline* o, float cx, float cy, float r, float from, float to) {
    int steps = (int)fabsf((to - from) / 9.0f) + 1; float px = 0, py = 0;
    for (int i = 0; i <= steps; i++) { float a = (from + (to - from) * i / steps) * 3.14159265f / 180, x = cx + r * cosf(a), y = cy + r * sinf(a); if (i) segment(o, px, py, x, y); px = x; py = y; }
}
static float number(const char** p) { while (**p == ' ' || **p == ',') (*p)++; char* end; float v = strtof(*p, &end); *p = end; return v; }
static bool outline_parse(const char* p, struct outline* o) {
    bool fill = *p == '!'; float x = 0, y = 0, sx = 0, sy = 0; if (fill) p++; o->n = o->dots = 0;
    while (*p) {
        char c = *p++; if (c == ' ') continue;
        if (c == 'M') { x = sx = number(&p); y = sy = number(&p); }
        else if (c == 'L') { float nx = number(&p), ny = number(&p); segment(o, x, y, nx, ny); x = nx; y = ny; }
        else if (c == 'H') { float nx = number(&p); segment(o, x, y, nx, y); x = nx; }
        else if (c == 'V') { float ny = number(&p); segment(o, x, y, x, ny); y = ny; }
        else if (c == 'Z') { if (x != sx || y != sy) segment(o, x, y, sx, sy); x = sx; y = sy; }
        else if (c == 'C' || c == 'Q') {
            float ax = number(&p), ay = number(&p), bx, by, ex, ey;
            if (c == 'C') { bx = number(&p); by = number(&p); ex = number(&p); ey = number(&p); }
            else { ex = number(&p); ey = number(&p); bx = ex + (ax - ex) * 2 / 3; by = ey + (ay - ey) * 2 / 3; ax = x + (ax - x) * 2 / 3; ay = y + (ay - y) * 2 / 3; }
            float px = x, py = y;
            for (int i = 1; i <= 12; i++) { float t = i / 12.0f, u = 1 - t, nx = u * u * u * x + 3 * u * u * t * ax + 3 * u * t * t * bx + t * t * t * ex, ny = u * u * u * y + 3 * u * u * t * ay + 3 * u * t * t * by + t * t * t * ey; segment(o, px, py, nx, ny); px = nx; py = ny; }
            x = ex; y = ey;
        } else if (c == 'O') { float cx = number(&p), cy = number(&p), r = number(&p); arc(o, cx, cy, r, 0, 360); }
        else if (c == 'A') { float cx = number(&p), cy = number(&p), r = number(&p), a = number(&p), b = number(&p); arc(o, cx, cy, r, a, b); }
        else if (c == 'R') {
            float rx = number(&p), ry = number(&p), w = number(&p), h = number(&p), r = number(&p);
            segment(o, rx + r, ry, rx + w - r, ry); segment(o, rx + w, ry + r, rx + w, ry + h - r); segment(o, rx + w - r, ry + h, rx + r, ry + h); segment(o, rx, ry + h - r, rx, ry + r);
            arc(o, rx + r, ry + r, r, 180, 270); arc(o, rx + w - r, ry + r, r, 270, 360); arc(o, rx + w - r, ry + h - r, r, 0, 90); arc(o, rx + r, ry + h - r, r, 90, 180);
        } else if (c == 'D') { float dx = number(&p), dy = number(&p); if (o->dots < 16) { o->dx[o->dots] = dx; o->dy[o->dots++] = dy; } }
        else return fill;
    }
    return fill;
}
static float distance2(const struct outline* o, int i, float x, float y) {
    float dx = o->x1[i] - o->x0[i], dy = o->y1[i] - o->y0[i], l = dx * dx + dy * dy, t = l > 0 ? ((x - o->x0[i]) * dx + (y - o->y0[i]) * dy) / l : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t; dx = o->x0[i] + t * dx - x; dy = o->y0[i] + t * dy - y; return dx * dx + dy * dy;
}
static uint8_t* rasterize(int glyph, int size) {   /* size: physical pixels; the coverage of size x size pixels */
    static struct outline o; uint8_t* out = calloc((size_t)size, (size_t)size); if (!out) return NULL;
    bool fill = outline_parse(GLYPHS[glyph], &o); float unit = 24.0f / size, half = size >= 28 ? 0.8f : size >= 20 ? 0.85f : 0.9f;
    if (half < unit * 0.55f) half = unit * 0.55f;   /* never thinner than about one pixel */
    for (int j = 0; j < size; j++) for (int i = 0; i < size; i++) {
        float x = (i + 0.5f) * unit, y = (j + 0.5f) * unit, best = 1e9f, cover = 0;
        for (int s = 0; s < o.n; s++) { float d = distance2(&o, s, x, y); if (d < best) best = d; }
        if (fill) {
            int inside = 0;
            for (int k = 0; k < 16; k++) { float sx = (i + (k % 4 + 0.5f) / 4) * unit, sy = (j + (k / 4 + 0.5f) / 4) * unit; bool in = false;
                for (int s = 0; s < o.n; s++) if ((o.y0[s] > sy) != (o.y1[s] > sy) && sx < o.x0[s] + (sy - o.y0[s]) * (o.x1[s] - o.x0[s]) / (o.y1[s] - o.y0[s])) in = !in;
                inside += in; }
            cover = inside / 16.0f; float edge = (0.45f - sqrtf(best)) / unit + 0.5f; if (edge > cover) cover = edge;
        } else cover = (half - sqrtf(best)) / unit + 0.5f;
        for (int d = 0; d < o.dots; d++) { float dx = o.dx[d] - x, dy = o.dy[d] - y, c = (1.35f - sqrtf(dx * dx + dy * dy)) / unit + 0.5f; if (c > cover) cover = c; }
        out[j * size + i] = (uint8_t)(cover <= 0 ? 0 : cover >= 1 ? 255 : cover * 255 + 0.5f);
    }
    return out;
}
void ui_glyph_a(int glyph, int x, int y, int size, uint32_t color, int alpha) {
    static struct { int glyph, size; uint8_t* bits; } cache[256];
    if (glyph <= G_NONE || glyph >= G_COUNT || size <= 0 || !GLYPHS[glyph] || !canvas_get()) return;
    int px = PX(x), py = PY(y), ps = scale == 120 ? size : (size * scale + 60) / 120; if (ps <= 0 || ps > 512) return;
    unsigned slot = (unsigned)(glyph * 31 + ps) % 256;
    if (cache[slot].glyph != glyph || cache[slot].size != ps) { free(cache[slot].bits); cache[slot].bits = rasterize(glyph, ps); cache[slot].glyph = cache[slot].bits ? glyph : 0; cache[slot].size = ps; }
    const uint8_t* bits = cache[slot].bits; if (!bits) return;
    for (int j = 0; j < ps; j++) { int yy = py + j; if (yy < 0 || yy >= ch) continue;
        for (int i = 0; i < ps; i++) { int xx = px + i; if (xx < 0 || xx >= cw) continue; unsigned a = bits[j * ps + i]; if (!a) continue;
            a = (a + (a >> 7)) * (unsigned)(alpha + (alpha >> 7)) >> 8; uint32_t* d = &canvas[yy * cw + xx]; *d = mix(*d, color, a); } }
}
void ui_glyph(int glyph, int x, int y, int size, uint32_t color) { ui_glyph_a(glyph, x, y, size, color, 255); }

/* ---- text ---- */
static int text_px64(int px) { return (int)((int64_t)px * 64 * scale / 120 * ui_text_scale() / 100); }
static int text_bold64(int px, int bold) { return bold ? (int)((int64_t)px * 64 * scale / 120 * ui_text_scale() / 100 / 26) : 0; }
static int bitmap_font(int px, int bold) { return px >= 40 ? UF_HUGE : px >= 18 ? UF_TITLE : px <= 12 ? UF_SMALL : bold ? UF_UIB : UF_UI; }
int ui_txt_wn(const char* s, int n, int px, int bold) {
    static struct { uint64_t key; int width; } memo[1024];
    if (!s || n <= 0 || !s[0]) return 0;
    scale = aurora_canvas_scale(); if (!aurora_text_ready()) { char part[512]; snprintf(part, sizeof(part), "%.*s", n, s); return ui_text_width(part, bitmap_font(px, bold)); }
    uint64_t key = 1469598103934665603ULL; for (int i = 0; i < n && s[i]; i++) { key ^= (unsigned char)s[i]; key *= 1099511628211ULL; }
    key ^= (uint64_t)(unsigned)(px * 4 + (bold ? 1 : 0)) * 0x9E3779B97F4A7C15ULL; key ^= (uint64_t)(unsigned)(scale * 1000 + ui_text_scale()) << 32; if (!key) key = 1;
    unsigned slot = (unsigned)(key % 1024); if (memo[slot].key == key) return memo[slot].width;
    int64_t advance = aurora_text_run(s, n, text_px64(px), text_bold64(px, bold), 0, 0, 0, NULL, 0, 0, 0);
    int width = (int)((advance * 120 + 64 * scale - 1) / (64 * scale)); memo[slot].key = key; memo[slot].width = width; return width;
}
int ui_txt_w(const char* s, int px, int bold) { return ui_txt_wn(s, s ? (int)strlen(s) : 0, px, bold); }
static char said[128]; void ui_say(const char* name) { snprintf(said, sizeof(said), "%s", name); }
static void note(int kind, int x, int y, int w, int h, const char* text, int state) {
    bool named = said[0] && kind == APPUI_A11Y_BUTTON; if (appui_a11y_note) appui_a11y_note(kind, x, y, w, h, named ? said : text, state); if (named) said[0] = 0;
}
static int draw_text(int x, int cy, const char* s, int n, int px, int bold, uint32_t color) {
    if (!s || n <= 0 || !s[0] || !canvas_get()) return x;
    if (!aurora_text_ready()) { int font = bitmap_font(px, bold); return ui_text_n(x, cy - ui_font_height(font) / 2, s, n, font, color); }
    int size = text_px64(px), baseline = PY(cy) + (size * 23 + 64 * 32) / (64 * 64);   /* half the capitals' height below the centre line */
    int64_t advance = aurora_text_run(s, n, size, text_bold64(px, bold), PX(x), baseline, color, canvas, cw, ch, cw);
    return x + (int)((advance * 120 + 64 * scale - 1) / (64 * scale));
}
int ui_txt_n(int x, int cy, const char* s, int n, int px, int bold, uint32_t color) { return draw_text(x, cy, s, n, px, bold, color); }
int ui_txt(int x, int cy, const char* s, int px, int bold, uint32_t color) {
    int end = draw_text(x, cy, s, s ? (int)strlen(s) : 0, px, bold, color); if (s && s[0]) note(APPUI_A11Y_TEXT, x, cy - px / 2, end - x, px, s, px >= 17 ? APPUI_F_TITLE : APPUI_F_BODY); return end;
}
void ui_txt_c(int cx, int cy, const char* s, int px, int bold, uint32_t color) { ui_txt(cx - ui_txt_w(s, px, bold) / 2, cy, s, px, bold, color); }
void ui_txt_r(int right, int cy, const char* s, int px, int bold, uint32_t color) { ui_txt(right - ui_txt_w(s, px, bold), cy, s, px, bold, color); }
static int fitting(const char* s, int w, int px, int bold) {   /* bytes that fit before "..." */
    int n = (int)strlen(s), low = 0, high = n, room = w - ui_txt_w("...", px, bold);
    while (low < high) { int mid = (low + high + 1) / 2; while (mid > low && ((unsigned char)s[mid] & 0xC0) == 0x80) mid--; if (mid == low) { high = low; break; } if (ui_txt_wn(s, mid, px, bold) <= room) low = mid; else high = mid - 1; }
    while (low > 0 && ((unsigned char)s[low] & 0xC0) == 0x80) low--;
    return low;
}
int ui_txt_fit(int x, int cy, int w, const char* s, int px, int bold, uint32_t color) {
    if (!s || w <= 0) return x;
    if (ui_txt_w(s, px, bold) <= w) return ui_txt(x, cy, s, px, bold, color);
    char part[1100]; int n = fitting(s, w, px, bold); if (n > 1024) n = 1024;
    memcpy(part, s, (size_t)n); while (n > 0 && part[n - 1] == ' ') n--; strcpy(part + n, "...");
    int end = draw_text(x, cy, part, n + 3, px, bold, color); note(APPUI_A11Y_TEXT, x, cy - px / 2, end - x, px, s, APPUI_F_BODY); return end;
}
void ui_txt_fit_c(int cx, int cy, int w, const char* s, int px, int bold, uint32_t color) {
    int width = ui_txt_w(s, px, bold); if (width <= w) ui_txt(cx - width / 2, cy, s, px, bold, color); else ui_txt_fit(cx - w / 2, cy, w, s, px, bold, color);
}
int ui_para(int x, int y, int w, const char* s, int px, int line, uint32_t color, int max_lines) {
    int row = 0; const char* all = s; if (!s) return y;
    while (*s && row < max_lines) {
        const char* end = strchr(s, '\n'); int n = end ? (int)(end - s) : (int)strlen(s), take = 0;
        if (ui_txt_wn(s, n, px, 0) <= w) take = n;
        else { for (int i = 1; i <= n; i++) if (i == n || s[i] == ' ') { if (ui_txt_wn(s, i, px, 0) > w) break; take = i; }
            if (!take) { take = 1; while (take < n && ui_txt_wn(s, take + 1, px, 0) <= w) take++; while (take > 1 && ((unsigned char)s[take] & 0xC0) == 0x80) take--; } }
        if (row == max_lines - 1 && s[take]) { char rest[1024]; snprintf(rest, sizeof(rest), "%.*s", n, s); int keep = fitting(rest, w, px, 0); snprintf(rest + keep, sizeof(rest) - (size_t)keep, "..."); draw_text(x, y + row * line + line / 2, rest, (int)strlen(rest), px, 0, color); row++; break; }
        draw_text(x, y + row * line + line / 2, s, take, px, 0, color); s += take; row++;
        if (*s == '\n') s++; else while (*s == ' ') s++;
    }
    note(APPUI_A11Y_TEXT, x, y, w, row * line, all, APPUI_F_BODY); return y + row * line;
}

/* ---- shapes ---- */
void ui_fill(int x, int y, int w, int h, uint32_t color) { ui_blend_rect(x, y, w, h, color, 255); }
void ui_box(int x, int y, int w, int h, int r, uint32_t color) { ui_rrect(x, y, w, h, r, color, 255); }
void ui_card(int x, int y, int w, int h) { ui_rrect(x, y, w, h, 12, UI_CARD, 255); ui_rrect_stroke(x, y, w, h, 12, 0xFFFFFF, 12); }
void ui_hair(int x, int y, int w) { ui_blend_rect(x, y, w, 1, 0xFFFFFF, 18); }
void ui_vhair(int x, int y, int h) { ui_blend_rect(x, y, 1, h, 0xFFFFFF, 18); }
/* A clipped area: what is drawn above or below it is put back from a copy afterwards (macui's shapes know no clip). */
#define SPILL 220
static struct { bool on; int x, y, w, h, top, top_rows, bottom, bottom_rows; uint32_t* saved; size_t size; } clip;
void ui_clip(int x, int y, int w, int h) {
    if (clip.on) ui_unclip();
    if (!canvas_get()) return;
    if (h < 0) h = 0;
    clip.x = x; clip.y = y; clip.w = w; clip.h = h; clip.bottom = PY(y + h); if (clip.bottom < 0) clip.bottom = 0; if (clip.bottom > ch) clip.bottom = ch;
    int top = PY(y), spill = SPILL * scale / 120; if (top < 0) top = 0; if (top > ch) top = ch;
    clip.top_rows = top < spill ? top : spill; clip.top = top - clip.top_rows; clip.bottom_rows = ch - clip.bottom < spill ? ch - clip.bottom : spill;
    size_t need = (size_t)(clip.top_rows + clip.bottom_rows) * (size_t)cw;
    if (need > clip.size) { uint32_t* p = realloc(clip.saved, need * 4); if (!p) return; clip.saved = p; clip.size = need; }
    if (clip.top_rows) memcpy(clip.saved, canvas + (size_t)clip.top * cw, (size_t)clip.top_rows * cw * 4);
    if (clip.bottom_rows) memcpy(clip.saved + (size_t)clip.top_rows * cw, canvas + (size_t)clip.bottom * cw, (size_t)clip.bottom_rows * cw * 4);
    clip.on = true;
}
void ui_unclip(void) {
    if (!clip.on || !canvas_get()) return;
    clip.on = false;
    if (clip.top_rows) memcpy(canvas + (size_t)clip.top * cw, clip.saved, (size_t)clip.top_rows * cw * 4);
    if (clip.bottom_rows) memcpy(canvas + (size_t)clip.bottom * cw, clip.saved + (size_t)clip.top_rows * cw, (size_t)clip.bottom_rows * cw * 4);
}

/* ---- controls ---- */
struct hot { int id, x, y, w, h, shape; const char* tip; };
#define HOTS 1024
static struct hot hots[HOTS], menu_hots[64]; static int hot_count, menu_hot_count; static bool overlay_drawing;
static int hover_id, held_id, pointer_x = -1, pointer_y = -1; static bool pointer_down;
static int frame_w, frame_h; static double frame_time, frame_step;
static double seconds(void) { return (double)app_ms() / 1000.0; }
void ui_hot(int id, int x, int y, int w, int h) {
    if (overlay_drawing) { if (menu_hot_count < 64) menu_hots[menu_hot_count++] = (struct hot){id, x, y, w, h, UI_CURSOR_ARROW, NULL}; return; }
    if (clip.on) { int r = x + w, b = y + h; if (x < clip.x) x = clip.x; if (y < clip.y) y = clip.y; if (r > clip.x + clip.w) r = clip.x + clip.w; if (b > clip.y + clip.h) b = clip.y + clip.h; w = r - x; h = b - y; }
    if (w <= 0 || h <= 0) { x = y = -100000; w = h = 1; }
    if (hot_count < HOTS) hots[hot_count++] = (struct hot){id, x, y, w, h, UI_CURSOR_ARROW, NULL};
}
void ui_tip(const char* text) { if (hot_count && !overlay_drawing) hots[hot_count - 1].tip = text; }
void ui_hand(int shape) { if (hot_count && !overlay_drawing) hots[hot_count - 1].shape = shape; }
static const struct hot* hot_at(int x, int y) {
    const struct hot* list = ui_overlay_open() ? menu_hots : hots; int n = ui_overlay_open() ? menu_hot_count : hot_count;
    for (int i = n - 1; i >= 0; i--) if (x >= list[i].x && y >= list[i].y && x < list[i].x + list[i].w && y < list[i].y + list[i].h) return &list[i];
    return NULL;
}
int ui_at(int x, int y) { const struct hot* h = hot_at(x, y); return h ? h->id : 0; }
bool ui_over(int id) { return id && hover_id == id && ui_overlay_open() == overlay_drawing; }
bool ui_held(int id) { return id && pointer_down && held_id == id && ui_over(id); }

static uint32_t ink(int flags) { return flags & UI_OFF ? UI_FAINT : flags & UI_DANGER ? UI_RED : UI_TEXT; }
void ui_icon_button(int id, int x, int y, int size, int glyph, int flags, const char* tip) {
    uint32_t color = ink(flags); int g = size >= 40 ? 22 : size >= 30 ? 18 : 15;
    if (!(flags & UI_OFF)) ui_hot(id, x, y, size, size); else ui_hot(0, x, y, size, size);
    if (tip) ui_tip(tip);
    if (flags & UI_PRIMARY) { ui_rrect(x, y, size, size, 8, ui_held(id) ? ui_shade(ui_accent, -12) : ui_over(id) ? ui_shade(ui_accent, 12) : ui_accent, 255); color = 0xFFFFFF; }
    else if (flags & UI_ON) { ui_rrect(x, y, size, size, 8, ui_accent, 56); color = ui_shade(ui_accent, 25); }
    else if (ui_held(id)) ui_rrect(x, y, size, size, 8, 0xFFFFFF, 40);
    else if (ui_over(id)) ui_rrect(x, y, size, size, 8, 0xFFFFFF, 24);
    ui_glyph_a(glyph, x + (size - g) / 2, y + (size - g) / 2, g, color, flags & UI_OFF ? 130 : 255);
    note(APPUI_A11Y_BUTTON, x, y, size, size, tip ? tip : "", (flags & UI_PRIMARY) != 0);
}
int ui_button_w(const char* label, int glyph) { return ui_txt_w(label, 13, 1) + (glyph ? 22 : 0) + 28; }
void ui_button(int id, int x, int y, int w, int h, const char* label, int glyph, int flags) {
    uint32_t color = ink(flags); int r = h >= 30 ? 8 : 7; bool over = ui_over(id), held = ui_held(id);
    if (!(flags & UI_OFF)) ui_hot(id, x, y, w, h);
    if (flags & UI_PRIMARY) {
        uint32_t base = flags & UI_DANGER ? 0xE5382E : ui_accent;
        if (flags & UI_OFF) { ui_rrect(x, y, w, h, r, base, 70); color = 0xB8BBC4; }
        else { ui_rrect(x, y, w, h, r, held ? ui_shade(base, -14) : over ? ui_shade(base, 12) : base, 255); color = 0xFFFFFF; }
    } else if (flags & UI_GHOST) { if (held) ui_rrect(x, y, w, h, r, 0xFFFFFF, 36); else if (over) ui_rrect(x, y, w, h, r, 0xFFFFFF, 22); if (!(flags & (UI_OFF | UI_DANGER))) color = ui_shade(ui_accent, 18); }
    else if (flags & UI_DANGER) ui_rrect(x, y, w, h, r, UI_RED, held ? 76 : over ? 60 : 40);
    else { ui_rrect(x, y, w, h, r, held ? 0x3E4047 : over ? 0x3A3B42 : 0x32333A, flags & UI_OFF ? 120 : 255); ui_rrect_stroke(x, y, w, h, r, 0xFFFFFF, 14); }
    int width = ui_txt_w(label, 13, 1) + (glyph ? 22 : 0), at = flags & UI_LEFT ? x + 12 : x + (w - width) / 2; if (at < x + 6) at = x + 6;
    if (glyph) { ui_glyph(glyph, at, y + (h - 16) / 2, 16, color); at += 22; }
    draw_text(at, y + h / 2, label, (int)strlen(label), 13, 1, color);
    note(APPUI_A11Y_BUTTON, x, y, w, h, label, (flags & UI_PRIMARY) != 0);
}
void ui_segments(int first, int x, int y, int w, int h, const char* const* labels, int n, int selected) {
    ui_rrect(x, y, w, h, 8, UI_FIELD, 255); ui_rrect_stroke(x, y, w, h, 8, 0xFFFFFF, 12);
    for (int i = 0; i < n; i++) {
        int left = x + w * i / n, width = x + w * (i + 1) / n - left; ui_hot(first + i, left, y, width, h);
        if (i == selected) { ui_rrect(left + 2, y + 3, width - 4, h - 4, 6, 0, 60); ui_rrect(left + 2, y + 2, width - 4, h - 4, 6, 0x4B4D55, 255); }
        else if (ui_over(first + i)) ui_rrect(left + 2, y + 2, width - 4, h - 4, 6, 0xFFFFFF, 16);
        int tw = ui_txt_w(labels[i], 13, i == selected); draw_text(left + (width - tw) / 2, y + h / 2, labels[i], (int)strlen(labels[i]), 13, i == selected, i == selected ? 0xFFFFFF : UI_SUB);
        note(APPUI_A11Y_SEGMENT, left, y, width, h, labels[i], i == selected);
    }
}
void ui_icon_segments(int first, int x, int y, int h, const int* glyphs, const char* const* tips, int n, int selected) {
    int w = n * (h + 6); ui_rrect(x, y, w, h, 8, UI_FIELD, 255); ui_rrect_stroke(x, y, w, h, 8, 0xFFFFFF, 12);
    for (int i = 0; i < n; i++) {
        int left = x + i * (h + 6), width = h + 6; ui_hot(first + i, left, y, width, h); if (tips) ui_tip(tips[i]);
        if (i == selected) { ui_rrect(left + 2, y + 3, width - 4, h - 4, 6, 0, 60); ui_rrect(left + 2, y + 2, width - 4, h - 4, 6, 0x4B4D55, 255); }
        else if (ui_over(first + i)) ui_rrect(left + 2, y + 2, width - 4, h - 4, 6, 0xFFFFFF, 16);
        ui_glyph(glyphs[i], left + (width - 16) / 2, y + (h - 16) / 2, 16, i == selected ? 0xFFFFFF : UI_SUB);
        note(APPUI_A11Y_SEGMENT, left, y, width, h, tips ? tips[i] : "", i == selected);
    }
}
void ui_switch(int id, int x, int y, bool on, int flags) {
    if (!(flags & UI_OFF)) ui_hot(id, x - 4, y - 4, 46, 30);
    ui_rrect(x, y, 38, 22, 11, on ? (ui_over(id) ? ui_shade(ui_accent, 10) : ui_accent) : ui_over(id) ? 0x54565E : 0x484A52, flags & UI_OFF ? 110 : 255);
    ui_circle(x + (on ? 27 : 11) - 0, y + 11, 9, 0, 40); ui_circle(x + (on ? 26 : 11), y + 10, 8, flags & UI_OFF ? 0xC0C2C8 : 0xFFFFFF, 255);
    note(APPUI_A11Y_TOGGLE, x, y, 38, 22, "", on);
}
void ui_slider(int id, int x, int y, int w, int permille) {
    if (permille < 0) permille = 0; if (permille > 1000) permille = 1000;
    ui_hot(id, x - 8, y - 4, w + 16, 28); int at = x + w * permille / 1000;
    ui_rrect(x, y + 8, w, 4, 2, 0x484A52, 255); if (at > x) ui_rrect(x, y + 8, at - x, 4, 2, ui_accent, 255);
    ui_circle(at, y + 11, 9, 0, 60); ui_circle(at, y + 10, ui_over(id) || held_id == id ? 9 : 8, 0xFFFFFF, 255);
}
int ui_slider_at(int x, int w, int pointer) { int v = w > 0 ? (pointer - x) * 1000 / w : 0; return v < 0 ? 0 : v > 1000 ? 1000 : v; }
void ui_progress(int x, int y, int w, int h, int permille, uint32_t color) {
    if (permille < 0) permille = 0; if (permille > 1000) permille = 1000;
    ui_rrect(x, y, w, h, h / 2, 0xFFFFFF, 26); int full = w * permille / 1000; if (permille && full < h) full = h; if (full > 0) ui_rrect(x, y, full, h, h / 2, color, 255);
}
void ui_side_head(int x, int y, const char* label) { ui_txt(x, y + 13, label, 11, 1, UI_FAINT); }
void ui_side_item(int id, int x, int y, int w, int glyph, uint32_t tint, const char* label, const char* badge, bool selected) {
    ui_hot(id, x, y, w, 32); note(APPUI_A11Y_ROW, x, y, w, 32, NULL, selected);
    if (selected) ui_rrect(x, y, w, 32, 8, 0xFFFFFF, 30); else if (ui_over(id)) ui_rrect(x, y, w, 32, 8, 0xFFFFFF, 14);
    int right = x + w - 10; if (badge && badge[0]) { right -= ui_txt_w(badge, 12, 0); ui_txt(right, y + 16, badge, 12, 0, UI_FAINT); right -= 8; }
    if (glyph) ui_glyph(glyph, x + 10, y + 7, 18, tint ? tint : ui_shade(ui_accent, 10));
    ui_txt_fit(x + (glyph ? 38 : 12), y + 16, right - x - (glyph ? 38 : 12), label, 13, selected, selected ? 0xFFFFFF : UI_TEXT);
}
void ui_row(int id, int x, int y, int w, int h, bool selected) {
    ui_hot(id, x, y, w, h); note(APPUI_A11Y_ROW, x, y, w, h, NULL, selected);
    if (selected) ui_rrect(x, y, w, h, 7, ui_accent, app_focused() ? 210 : 90); else if (ui_over(id)) ui_rrect(x, y, w, h, 7, 0xFFFFFF, 14);
}
void ui_empty(int cx, int cy, int glyph, const char* title, const char* text) {
    ui_circle(cx, cy - 34, 34, 0xFFFFFF, 14); ui_glyph(glyph, cx - 16, cy - 50, 32, UI_FAINT);
    ui_txt_c(cx, cy + 24, title, 16, 1, UI_TEXT); if (text) ui_txt_c(cx, cy + 48, text, 13, 0, UI_SUB);
}
void ui_avatar_letter(int x, int y, int size, const char* name) {
    static const uint32_t tones[] = {0x5E5CE6, 0x0A84FF, 0x30B0C7, 0x34C759, 0xFF9F0A, 0xFF375F, 0xBF5AF2, 0xA2845E}; unsigned h = 0; for (const char* p = name; p && *p; p++) h = h * 31 + (unsigned char)*p;
    uint32_t tone = tones[h % 8]; ui_rrect_vgrad(x, y, size, size, size / 2, ui_shade(tone, 18), ui_shade(tone, -10), 255);
    char letter[8] = "?"; if (name && name[0]) { int n = 1; while (n < 4 && ((unsigned char)name[n] & 0xC0) == 0x80) n++; memcpy(letter, name, (size_t)n); letter[n] = 0; if (n == 1) letter[0] = (char)toupper((unsigned char)letter[0]); }
    int px = size * 45 / 100; draw_text(x + (size - ui_txt_w(letter, px, 1)) / 2, y + size / 2, letter, (int)strlen(letter), px, 1, 0xFFFFFF);
}

/* ---- text entry ---- */
void ui_edit_set(struct ui_edit* e, const char* text) { snprintf(e->text, sizeof(e->text), "%s", text ? text : ""); e->cursor = e->anchor = (int)strlen(e->text); e->shift = 0; }
void ui_edit_all(struct ui_edit* e) { e->anchor = 0; e->cursor = (int)strlen(e->text); }
static int step_left(const char* s, int i) { if (i > 0) i--; while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--; return i; }
static int step_right(const char* s, int i) { if (s[i]) i++; while (((unsigned char)s[i] & 0xC0) == 0x80) i++; return i; }
static bool word_char(char c) { return isalnum((unsigned char)c) || c == '_' || ((unsigned char)c & 0x80); }
static void edit_remove(struct ui_edit* e, int a, int b) { if (a > b) { int t = a; a = b; b = t; } memmove(e->text + a, e->text + b, strlen(e->text + b) + 1); e->cursor = e->anchor = a; }
static struct ui_edit* paste_target;
static void edit_insert(struct ui_edit* e, const char* s, size_t n) {
    char clean[1024]; size_t used = 0; for (size_t i = 0; i < n && used < sizeof(clean) - 1; i++) if ((unsigned char)s[i] >= 32 && s[i] != 127) clean[used++] = s[i]; else if (s[i] == '\n' || s[i] == '\t') clean[used++] = ' ';
    if (e->cursor != e->anchor) edit_remove(e, e->cursor, e->anchor);
    size_t length = strlen(e->text), fit = sizeof(e->text) - 1 - length; if (used > fit) { used = fit; while (used && ((unsigned char)clean[used] & 0xC0) == 0x80) used--; }   /* no half character at the end */
    memmove(e->text + e->cursor + used, e->text + e->cursor, length - (size_t)e->cursor + 1); memcpy(e->text + e->cursor, clean, used); e->cursor += (int)used; e->anchor = e->cursor;
}
static void edit_pasted(const char* text, size_t size) { if (paste_target) { edit_insert(paste_target, text, size); app_redraw(); } }
bool ui_edit_key(struct ui_edit* e, uint32_t sym, unsigned mods, const char* utf8) {
    int length = (int)strlen(e->text); bool shift = mods & APP_SHIFT, ctrl = mods & APP_CTRL; int to = -1;
    if (e->cursor > length) e->cursor = length; if (e->anchor > length) e->anchor = length;
    switch (sym) {
    case XKB_KEY_Left: to = !shift && !ctrl && e->cursor != e->anchor ? (e->cursor < e->anchor ? e->cursor : e->anchor) : step_left(e->text, e->cursor);
        if (ctrl) { while (to > 0 && !word_char(e->text[to])) to = step_left(e->text, to); while (to > 0 && word_char(e->text[to - 1])) to = step_left(e->text, to); } break;
    case XKB_KEY_Right: to = !shift && !ctrl && e->cursor != e->anchor ? (e->cursor > e->anchor ? e->cursor : e->anchor) : step_right(e->text, e->cursor);
        if (ctrl) { while (e->text[to] && word_char(e->text[to])) to = step_right(e->text, to); while (e->text[to] && !word_char(e->text[to])) to = step_right(e->text, to); } break;
    case XKB_KEY_Home: to = 0; break;
    case XKB_KEY_End: to = length; break;
    case XKB_KEY_BackSpace: if (e->cursor == e->anchor) { int from = step_left(e->text, e->cursor); if (ctrl) { while (from > 0 && !word_char(e->text[from])) from--; while (from > 0 && word_char(e->text[from - 1])) from--; } e->anchor = from; } if (e->cursor != e->anchor) edit_remove(e, e->cursor, e->anchor); return true;
    case XKB_KEY_Delete: if (e->cursor == e->anchor) e->anchor = step_right(e->text, e->cursor); if (e->cursor != e->anchor) edit_remove(e, e->cursor, e->anchor); return true;
    default: break;
    }
    if (to >= 0) { e->cursor = to; if (!shift) e->anchor = to; return true; }
    if (ctrl && !(mods & APP_ALT)) {
        int a = e->cursor < e->anchor ? e->cursor : e->anchor, b = e->cursor < e->anchor ? e->anchor : e->cursor;
        if (sym == XKB_KEY_a || sym == XKB_KEY_A) { ui_edit_all(e); return true; }
        if (e->secret && (sym == XKB_KEY_c || sym == XKB_KEY_C || sym == XKB_KEY_x || sym == XKB_KEY_X)) return true;
        if (sym == XKB_KEY_c || sym == XKB_KEY_C) { if (b > a) app_copy(e->text + a, (size_t)(b - a)); return true; }
        if (sym == XKB_KEY_x || sym == XKB_KEY_X) { if (b > a) { app_copy(e->text + a, (size_t)(b - a)); edit_remove(e, a, b); } return true; }
        if (sym == XKB_KEY_v || sym == XKB_KEY_V) { paste_target = e; app_paste(edit_pasted); return true; }
        return false;
    }
    if (utf8 && utf8[0] && (unsigned char)utf8[0] >= 32 && utf8[0] != 127 && !(mods & (APP_ALT | APP_SUPER))) { edit_insert(e, utf8, strlen(utf8)); return true; }
    return false;
}
static struct { int id, x, secret; } entries[8]; static int entry_at;
static int entry_x(const struct ui_edit* e, int at, bool secret) { if (!secret) return ui_txt_wn(e->text, at, 14, 0); int n = 0; for (int i = 0; i < at; i++) n += ((unsigned char)e->text[i] & 0xC0) != 0x80; return n * 11; }
void ui_edit_click(struct ui_edit* e, int id, int x) {
    for (int i = 0; i < 8; i++) if (entries[i].id == id) {
        int best = 0, distance = 1 << 30; for (int at = 0;; at = step_right(e->text, at)) { int d = abs(entries[i].x - e->shift + entry_x(e, at, entries[i].secret) - x); if (d < distance) { distance = d; best = at; } if (!e->text[at]) break; }
        e->cursor = best; if (!(app_mods() & APP_SHIFT)) e->anchor = best;
        if (app_clicks() == 2) { while (e->anchor > 0 && word_char(e->text[e->anchor - 1])) e->anchor--; while (e->text[e->cursor] && word_char(e->text[e->cursor])) e->cursor++; }
        if (app_clicks() >= 3) ui_edit_all(e);
        return;
    }
}
void ui_entry(int id, int x, int y, int w, int h, struct ui_edit* e, bool focused, const char* placeholder, int glyph, int flags) {
    bool secret = flags & UI_SECRET; e->secret = secret; ui_hot(id, x, y, w, h); ui_hand(UI_CURSOR_TEXT);
    ui_rrect(x, y, w, h, 8, focused ? 0x202126 : UI_FIELD, 255);
    if (focused) { ui_rrect_stroke(x - 1, y - 1, w + 2, h + 2, 9, ui_accent, 90); ui_rrect_stroke(x, y, w, h, 8, ui_accent, 255); } else ui_rrect_stroke(x, y, w, h, 8, 0xFFFFFF, ui_over(id) ? 40 : 22);
    int left = x + 11, right = x + w - 10, cy = y + h / 2; if (glyph) { ui_glyph(glyph, x + 9, cy - 8, 16, UI_SUB); left = x + 32; }
    entries[entry_at].id = id; entries[entry_at].x = left; entries[entry_at].secret = secret; entry_at = (entry_at + 1) & 7;
    int room = right - left, caret = entry_x(e, e->cursor, secret), total = entry_x(e, (int)strlen(e->text), secret);
    if (!focused || total <= room) e->shift = 0; else { if (caret - e->shift > room) e->shift = caret - room; if (caret - e->shift < 0) e->shift = caret; if (total - e->shift < room) e->shift = total - room; }
    if (!e->text[0]) { if (placeholder) draw_text(left + (focused ? 3 : 0), cy, placeholder, (int)strlen(placeholder), 14, 0, UI_FAINT); }
    if (focused && e->cursor != e->anchor) { int a = entry_x(e, e->anchor, secret), b = caret; if (a > b) { int t = a; a = b; b = t; } a -= e->shift; b -= e->shift; if (a < 0) a = 0; if (b > room) b = room; if (b > a) ui_rrect(left + a, cy - 10, b - a, 20, 3, ui_accent, 110); }
    if (secret) { int n = total / 11; for (int i = 0; i < n; i++) { int cx = left + i * 11 + 5 - e->shift; if (cx >= left && cx < right) ui_circle(cx, cy, 3, UI_TEXT, 255); } }
    else if (e->text[0]) {   /* only the characters inside the field */
        int from = 0, to = (int)strlen(e->text); while (e->text[from] && ui_txt_wn(e->text, step_right(e->text, from), 14, 0) <= e->shift) from = step_right(e->text, from);
        while (to > from && ui_txt_wn(e->text, to, 14, 0) - e->shift > room + 4) to = step_left(e->text, to);
        draw_text(left + ui_txt_wn(e->text, from, 14, 0) - e->shift, cy, e->text + from, to - from, 14, 0, UI_TEXT);
    }
    if (focused && e->cursor == e->anchor && (overlay_drawing || !ui_overlay_open())) ui_fill(left + caret - e->shift, cy - 9, 2, 18, ui_shade(ui_accent, 20));
    note(APPUI_A11Y_FIELD, x, y, w, h, secret ? "" : e->text, (focused ? 1 : 0) | (secret ? 2 : 0));
}

/* ---- scrolling ---- */
void ui_scroll_range(struct ui_scroll* s, int view, int total) {
    s->view = view; s->max = total > view ? total - view : 0;
    if (s->target > s->max) s->target = s->max; if (s->target < 0) s->target = 0; if (s->pos > s->max) s->pos = s->max;
    double d = s->target - s->pos; if (d < 0.6 && d > -0.6) { s->pos = s->target; return; }
    s->pos += d * (1 - 1 / (1 + frame_step / 0.045 + frame_step * frame_step / 0.004)); app_animate();
}
void ui_scroll_by(struct ui_scroll* s, int pixels) { s->target += pixels; if (s->target < 0) s->target = 0; if (s->target > s->max) s->target = s->max; app_redraw(); }
void ui_scroll_show(struct ui_scroll* s, int top, int bottom) { if (bottom - s->target > s->view) s->target = bottom - s->view; if (top < s->target) s->target = top; if (s->target < 0) s->target = 0; app_redraw(); }
static int thumb(const struct ui_scroll* s, int h, int* size) { *size = h * s->view / (s->view + s->max); if (*size < 28) *size = 28; return s->max ? (int)((h - *size) * s->pos / s->max) : 0; }
void ui_scrollbar(int id, int x, int y, int h, const struct ui_scroll* s) {
    if (s->max <= 0 || h < 40) return;
    int size, at = thumb(s, h, &size); ui_hot(id, x - 4, y, 12, h); bool big = ui_over(id) || (pointer_down && held_id == id);
    ui_rrect(big ? x - 2 : x, y + at + 2, big ? 7 : 5, size - 4, 3, 0xFFFFFF, big ? 110 : 60);
}
void ui_scroll_drag(struct ui_scroll* s, int y, int track_y, int track_h, int phase) {
    static int grab; int size, at = thumb(s, track_h, &size); if (s->max <= 0 || track_h <= size) return;
    if (phase == 0) grab = y - track_y >= at && y - track_y < at + size ? y - track_y - at : size / 2;
    s->pos = (double)(y - track_y - grab) * s->max / (track_h - size); if (s->pos < 0) s->pos = 0; if (s->pos > s->max) s->pos = s->max; s->target = s->pos; app_redraw();
}

/* ---- overlays ---- */
#define MENU_ITEMS 24
enum { OVER_MENU = UI_ID(0x7F01, 0), OVER_YES = UI_ID(0x7F02, 0), OVER_NO = UI_ID(0x7F02, 1), OVER_ENTRY = UI_ID(0x7F02, 2), OVER_SHEET = UI_ID(0x7F02, 3) };
static struct { bool open; int x, y, w, h, n, at; void (*pick)(int); struct { int id, glyph, flags; char label[80], keys[24]; } item[MENU_ITEMS]; } menu;
static struct { bool open, entry, secret; char title[120], text[800], yes[40]; int flags, yes_x, yes_y; void (*done)(bool); void (*text_done)(const char*); struct ui_edit edit; } sheet;
static struct { char text[256]; uint64_t until; } toast;
static uint64_t hover_since; static bool tip_shown;
bool ui_menu_open(void) { return menu.open; }
bool ui_asking(void) { return sheet.open; }
bool ui_ask_centre(int* x, int* y) { if (!sheet.open) return false; *x = sheet.yes_x; *y = sheet.yes_y; return sheet.yes_x > 0; }
bool ui_overlay_open(void) { return menu.open || sheet.open; }
void ui_menu(int x, int y, const struct ui_item* items, int n, void (*pick)(int)) {
    memset(&menu, 0, sizeof(menu)); menu.at = -1; menu.pick = pick; menu.w = 170; menu.h = 10;
    for (int i = 0; i < n && menu.n < MENU_ITEMS; i++) {
        menu.item[menu.n].id = items[i].id; menu.item[menu.n].glyph = items[i].glyph; menu.item[menu.n].flags = items[i].flags;
        if (items[i].label) { snprintf(menu.item[menu.n].label, sizeof(menu.item[0].label), "%s", items[i].label); snprintf(menu.item[menu.n].keys, sizeof(menu.item[0].keys), "%s", items[i].keys ? items[i].keys : "");
            int w = ui_txt_w(items[i].label, 13, 0) + 60 + (items[i].keys ? ui_txt_w(items[i].keys, 12, 0) + 24 : 0); if (w > menu.w) menu.w = w; menu.h += 30; } else menu.h += 9;
        menu.n++;
    }
    if (menu.w > frame_w - 12) menu.w = frame_w - 12;
    menu.x = x + menu.w > frame_w - 6 ? frame_w - 6 - menu.w : x; menu.y = y + menu.h > frame_h - 6 ? (y - menu.h > 6 ? y - menu.h : frame_h - 6 - menu.h) : y; if (menu.x < 6) menu.x = 6; if (menu.y < 6) menu.y = 6;
    menu.open = menu.n > 0; menu_hot_count = 0; app_redraw();
}
static void sheet_open(const char* title, const char* text, const char* yes, int flags) {
    memset(&sheet, 0, sizeof(sheet)); snprintf(sheet.title, sizeof(sheet.title), "%s", title); snprintf(sheet.text, sizeof(sheet.text), "%s", text ? text : ""); snprintf(sheet.yes, sizeof(sheet.yes), "%s", yes);
    sheet.flags = flags; sheet.open = true; menu.open = false; menu_hot_count = 0; app_redraw();
}
void ui_ask(const char* title, const char* text, const char* yes, int flags, void (*done)(bool)) { sheet_open(title, text, yes, flags); sheet.done = done; }
void ui_ask_text(const char* title, const char* text, const char* value, const char* yes, int select, void (*done)(const char*)) {
    sheet_open(title, text, yes, 0); sheet.entry = true; sheet.text_done = done; ui_edit_set(&sheet.edit, value);
    if (select < 0) ui_edit_all(&sheet.edit); else if (select > 0) { sheet.edit.anchor = 0; sheet.edit.cursor = select; }
}
void ui_ask_secret(const char* title, const char* text, const char* yes, int flags, void (*done)(const char*)) { sheet_open(title, text, yes, flags); sheet.entry = sheet.secret = true; sheet.text_done = done; ui_edit_set(&sheet.edit, ""); }
static void sheet_answer(bool yes) {
    if (yes && sheet.entry && !sheet.edit.text[0]) return;
    static char value[1024]; snprintf(value, sizeof(value), "%s", sheet.edit.text); void (*done)(bool) = sheet.done; void (*text_done)(const char*) = sheet.text_done; sheet.open = false; app_redraw();
    if (done) done(yes);
    if (text_done) text_done(yes ? value : NULL);
    explicit_bzero(value, sizeof(value)); if (!sheet.open) explicit_bzero(&sheet.edit, sizeof(sheet.edit));
}
void ui_toast(const char* text) { snprintf(toast.text, sizeof(toast.text), "%s", text); toast.until = app_ms() + 2600; app_redraw(); }
void ui_toastf(const char* format, ...) { char line[256]; va_list list; va_start(list, format); vsnprintf(line, sizeof(line), format, list); va_end(list); ui_toast(line); }

static void menu_draw(void) {
    ui_shadow(menu.x, menu.y, menu.w, menu.h, 10, 18, 120, 6);
    ui_rrect(menu.x, menu.y, menu.w, menu.h, 10, 0x2C2D33, 255); ui_rrect_stroke(menu.x, menu.y, menu.w, menu.h, 10, 0xFFFFFF, 34);
    ui_hot(OVER_SHEET, menu.x, menu.y, menu.w, menu.h);
    for (int i = 0, y = menu.y + 5; i < menu.n; i++) {
        if (!menu.item[i].label[0]) { ui_hair(menu.x + 10, y + 4, menu.w - 20); y += 9; continue; }
        bool off = menu.item[i].flags & UI_OFF, on = !off && (ui_over(OVER_MENU + i) || menu.at == i); uint32_t color = off ? UI_FAINT : on ? 0xFFFFFF : menu.item[i].flags & UI_DANGER ? UI_RED : UI_TEXT;
        if (!off) ui_hot(OVER_MENU + i, menu.x + 5, y, menu.w - 10, 30);
        if (on) ui_rrect(menu.x + 5, y, menu.w - 10, 30, 6, ui_accent, 255);
        int glyph = menu.item[i].flags & UI_ON ? G_CHECK : menu.item[i].glyph; if (glyph) ui_glyph(glyph, menu.x + 14, y + 7, 16, on ? 0xFFFFFF : menu.item[i].flags & UI_DANGER ? UI_RED : UI_SUB);
        draw_text(menu.x + 40, y + 15, menu.item[i].label, (int)strlen(menu.item[i].label), 13, 0, color);
        if (menu.item[i].keys[0]) { int w = ui_txt_w(menu.item[i].keys, 12, 0); draw_text(menu.x + menu.w - 14 - w, y + 15, menu.item[i].keys, (int)strlen(menu.item[i].keys), 12, 0, on ? 0xE4EEFF : UI_FAINT); }
        note(APPUI_A11Y_BUTTON, menu.x + 5, y, menu.w - 10, 30, menu.item[i].label, on); y += 30;
    }
}
static void sheet_draw(void) {
    int w = frame_w - 40 < 400 ? frame_w - 40 : 400, body = 0; ui_blend_rect(0, 0, frame_w, frame_h, 0, 120);
    for (const char* p = sheet.text; *p;) { int n = (int)strcspn(p, "\n"); body += 1 + (n ? ui_txt_wn(p, n, 13, 0) * 108 / 100 / (w - 48) : 0); p += n; if (*p) p++; }
    int h = 24 + 26 + (body ? body * 19 + 8 : 0) + (sheet.entry ? 46 : 0) + 16 + 32 + 22, x = (frame_w - w) / 2, y = (frame_h - h) / 2; if (y < 8) y = 8;
    ui_shadow(x, y, w, h, 14, 24, 150, 10); ui_rrect(x, y, w, h, 14, 0x2A2B30, 255); ui_rrect_stroke(x, y, w, h, 14, 0xFFFFFF, 34);
    ui_txt_fit(x + 24, y + 34, w - 48, sheet.title, 16, 1, UI_TEXT); int at = y + 54;
    if (body) at = ui_para(x + 24, at, w - 48, sheet.text, 13, 19, UI_SUB, body + 1) + 8;
    if (sheet.entry) { at += 4; ui_entry(OVER_ENTRY, x + 24, at, w - 48, 36, &sheet.edit, true, sheet.secret ? "Password" : "", sheet.secret ? G_LOCK : 0, sheet.secret ? UI_SECRET : 0); at += 42; }
    at += 12; int yes = ui_button_w(sheet.yes, 0), no = ui_button_w("Cancel", 0); if (yes < 92) yes = 92;
    ui_button(OVER_NO, x + w - 24 - yes - 10 - no, at, no, 32, "Cancel", 0, 0);
    sheet.yes_x = x + w - 24 - yes / 2; sheet.yes_y = at + 16; ui_button(OVER_YES, x + w - 24 - yes, at, yes, 32, sheet.yes, 0, UI_PRIMARY | (sheet.flags & UI_DANGER) | (sheet.entry && !sheet.edit.text[0] ? UI_OFF : 0));
}
void ui_frame_begin(int w, int h) {
    static double last; double now = seconds(); frame_step = now - last; if (frame_step <= 0) frame_step = 0.003; if (frame_step > 0.05) frame_step = 0.008; last = frame_time = now;
    frame_w = w; frame_h = h; hot_count = menu_hot_count = 0; clip.on = false; overlay_drawing = false; ui_hover_query();
}
void ui_frame_overlays(void) {
    if (clip.on) ui_unclip();
    overlay_drawing = true; if (sheet.open) sheet_draw(); if (menu.open) menu_draw(); overlay_drawing = false;
    if (toast.until > app_ms()) {
        int w = ui_txt_w(toast.text, 13, 0) + 32; if (w > frame_w - 24) w = frame_w - 24; int x = (frame_w - w) / 2, y = frame_h - 54;
        ui_shadow(x, y, w, 34, 17, 12, 90, 4); ui_rrect(x, y, w, 34, 17, 0x3A3B42, 255); ui_rrect_stroke(x, y, w, 34, 17, 0xFFFFFF, 30); ui_txt_fit(x + 16, y + 17, w - 32, toast.text, 13, 0, UI_TEXT);
    }
    const struct hot* h = hot_at(pointer_x, pointer_y); int id = h ? h->id : 0;
    if (id != hover_id) { hover_id = id; hover_since = app_ms(); tip_shown = false; app_redraw(); }
    if (h && h->tip && !ui_overlay_open() && !pointer_down && (tip_shown || app_ms() - hover_since >= 500)) {
        tip_shown = true; int w = ui_txt_w(h->tip, 12, 0) + 18, x = h->x + h->w / 2 - w / 2, y = h->y + h->h + 7; if (x + w > frame_w - 6) x = frame_w - 6 - w; if (x < 6) x = 6; if (y + 26 > frame_h - 4) y = h->y - 33;
        ui_shadow(x, y, w, 26, 7, 8, 80, 3); ui_rrect(x, y, w, 26, 7, 0x3A3B42, 255); ui_rrect_stroke(x, y, w, 26, 7, 0xFFFFFF, 30); draw_text(x + 9, y + 13, h->tip, (int)strlen(h->tip), 12, 0, UI_TEXT);
    }
}
bool ui_pointer(int x, int y, bool down) {
    bool changed = down != pointer_down; pointer_x = x; pointer_y = y; int id = ui_at(x, y);
    if (down && !pointer_down) held_id = id;
    if (!down && pointer_down) held_id = 0;
    pointer_down = down; if (changed && tip_shown) tip_shown = false;
    if (changed) hover_since = app_ms();
    if (id != hover_id) { hover_id = id; hover_since = app_ms(); tip_shown = false; if (menu.open) menu.at = -1; changed = true; }
    return changed;
}
int ui_pointer_shape(void) { const struct hot* h = hot_at(pointer_x, pointer_y); return h ? h->shape : UI_CURSOR_ARROW; }
bool ui_overlay_press(int x, int y) {
    if (menu.open) {
        int id = ui_at(x, y); if (UI_KIND(id) == UI_KIND(OVER_MENU)) { int picked = menu.item[UI_INDEX(id)].id; void (*pick)(int) = menu.pick; menu.open = false; app_redraw(); if (pick) pick(picked); }
        else if (id != OVER_SHEET) { menu.open = false; app_redraw(); }
        return true;
    }
    if (sheet.open) { int id = ui_at(x, y); if (id == OVER_YES) sheet_answer(true); else if (id == OVER_NO) sheet_answer(false); else if (id == OVER_ENTRY) ui_edit_click(&sheet.edit, id, x); return true; }
    return false;
}
bool ui_overlay_key(uint32_t sym, unsigned mods, const char* utf8) {
    if (menu.open) {
        if (sym == XKB_KEY_Escape) menu.open = false;
        else if (sym == XKB_KEY_Down || sym == XKB_KEY_Up) { int step = sym == XKB_KEY_Down ? 1 : -1; for (int k = 0, i = menu.at < 0 && step < 0 ? 0 : menu.at; k < menu.n; k++) { i = (i + step + menu.n) % menu.n; if (menu.item[i].label[0] && !(menu.item[i].flags & UI_OFF)) { menu.at = i; break; } } }
        else if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) && menu.at >= 0) { int picked = menu.item[menu.at].id; void (*pick)(int) = menu.pick; menu.open = false; if (pick) pick(picked); }
        app_redraw(); return true;
    }
    if (sheet.open) {
        if (sym == XKB_KEY_Escape) sheet_answer(false); else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) sheet_answer(true); else if (sheet.entry) ui_edit_key(&sheet.edit, sym, mods, utf8);
        app_redraw(); return true;
    }
    return false;
}
int ui_overlay_wait(uint64_t now) {
    int wait = -1; if (toast.until) wait = toast.until > now ? (int)(toast.until - now) : 0;
    if (hover_id && !tip_shown && !pointer_down && !ui_overlay_open()) { const struct hot* h = hot_at(pointer_x, pointer_y); if (h && h->tip) { int64_t left = (int64_t)(hover_since + 500) - (int64_t)now; if (left < 0) left = 0; if (wait < 0 || left < wait) wait = (int)left; } }
    return wait;
}
bool ui_overlay_tick(uint64_t now) {
    if (toast.until && now >= toast.until) { toast.until = 0; return true; }
    if (hover_id && !tip_shown && !pointer_down && !ui_overlay_open() && now - hover_since >= 500) { const struct hot* h = hot_at(pointer_x, pointer_y); return h && h->tip; }
    return false;
}
/* The older appui_px_* widgets (dialogs, settings pages) get the same hover look: each registers its rectangle. */
static int old_hover(int x, int y, int w, int h) { int id = UI_ID(0x7E00, (x * 7 + y * 1013) & 0x7FFF); ui_hot(id, x, y, w, h); return ui_held(id) ? 2 : ui_over(id) ? 1 : 0; }
void ui_hover_query(void) { appui_hover = old_hover; appui_accent = ui_accent; }

/* ---- pointer images: black strokes with a white rim; the arrow is the desktop's own sprite ---- */
void ui_cursor_image(int shape, uint32_t* argb, int w, int h, int scale120, int* hot_x, int* hot_y) {
    static const char* const lines[UI_CURSOR_COUNT] = {
        [UI_CURSOR_TEXT] = "M12 5.5 V18.5 M9 3.8 Q12 3.8 12 6 Q12 3.8 15 3.8 M9 20.2 Q12 20.2 12 18 Q12 20.2 15 20.2", [UI_CURSOR_CROSS] = "M12 2.5 V10 M12 14 V21.5 M2.5 12 H10 M14 12 H21.5 D12 12",
        [UI_CURSOR_HAND] = "M9 12 V5 Q9 3.6 10.3 3.6 Q11.6 3.6 11.6 5 V10.5 M11.6 9.5 Q14 9 14.2 10.8 Q16.3 10.3 16.6 12 Q18.8 11.6 18.8 13.6 V16 Q18.8 20.5 14.5 20.5 H12.5 Q10.2 20.5 9 18.5 L6 14 Q5.3 12.6 6.5 12 Q7.6 11.5 9 13.2",
        [UI_CURSOR_EW] = "M3 12 H21 M7 8 L3 12 L7 16 M17 8 L21 12 L17 16", [UI_CURSOR_NS] = "M12 3 V21 M8 7 L12 3 L16 7 M8 17 L12 21 L16 17",
        [UI_CURSOR_NWSE] = "M5.5 5.5 L18.5 18.5 M5.5 11 V5.5 H11 M18.5 13 V18.5 H13", [UI_CURSOR_NESW] = "M18.5 5.5 L5.5 18.5 M13 5.5 H18.5 V11 M5.5 13 V18.5 H11" };
    if (!lines[shape]) {   /* drawn over black and over white: the difference is the coverage */
        uint32_t* white = malloc((size_t)w * h * 4); *hot_x = *hot_y = 4; memset(argb, 0, (size_t)w * h * 4); if (!white) return;
        memset(white, 255, (size_t)w * h * 4); aurora_canvas_scaled(argb, w, h, scale120); ui_cursor_draw(4, 4); aurora_canvas_scaled(white, w, h, scale120); ui_cursor_draw(4, 4);
        for (int i = 0; i < w * h; i++) { int a = 255 - ((int)(white[i] & 255) - (int)(argb[i] & 255)); a = a < 0 ? 0 : a > 255 ? 255 : a; argb[i] = (uint32_t)a << 24 | (argb[i] & 0xFFFFFF); }
        free(white); return;
    }
    static struct outline o; outline_parse(lines[shape], &o); *hot_x = *hot_y = 12; float unit = 120.0f / scale120;
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        float x = (i + 0.5f) * unit, y = (j + 0.5f) * unit, best = 1e9f; for (int s = 0; s < o.n; s++) { float d = distance2(&o, s, x, y); if (d < best) best = d; }
        for (int d = 0; d < o.dots; d++) { float dx = o.dx[d] - x, dy = o.dy[d] - y; if (dx * dx + dy * dy < best) best = dx * dx + dy * dy; }
        float d = sqrtf(best), rim = (1.75f - d) / unit + 0.5f, ink_cover = (0.75f - d) / unit + 0.5f; rim = rim < 0 ? 0 : rim > 1 ? 1 : rim; ink_cover = ink_cover < 0 ? 0 : ink_cover > 1 ? 1 : ink_cover;
        uint32_t a = (uint32_t)(rim * 255), v = (uint32_t)(rim * (1 - ink_cover) * 255); argb[j * w + i] = a << 24 | v << 16 | v << 8 | v;
    }
}

/* ---- small helpers of the applications ---- */
uint32_t ui_mix_colors(uint32_t a, uint32_t b, int alpha) { return mix(a, b, (unsigned)(alpha + (alpha >> 7))); }
void ui_stroke(int x, int y, int w, int h, int r, int alpha) { ui_rrect_stroke(x, y, w, h, r, 0xFFFFFF, alpha); }
void ui_stroke_color(int x, int y, int w, int h, int r, uint32_t color, int alpha) { ui_rrect_stroke(x, y, w, h, r, color, alpha); }
void ui_tint(int x, int y, int w, int h, int r, uint32_t color, int alpha) { ui_rrect(x, y, w, h, r, color, alpha); }
void ui_grad(int x, int y, int w, int h, int r, uint32_t top, uint32_t bottom) { ui_rrect_vgrad(x, y, w, h, r, top, bottom, 255); }
void ui_dot(int cx, int cy, int r, uint32_t color) { ui_circle(cx, cy, r, color, 255); }
void ui_note_button(int x, int y, int w, int h, const char* label) { note(APPUI_A11Y_BUTTON, x, y, w, h, label, 0); }

/* ---- monospace cells ---- */
int ui_phys_scale(void) { return scale = aurora_canvas_scale(); }
int ui_to_phys_x(int x) { canvas_get(); return PX(x); }
int ui_to_phys_y(int y) { canvas_get(); return PY(y); }
void ui_mono_metrics(struct ui_mono* m, int px) {
    scale = aurora_canvas_scale(); int size = text_px64(px), advance, ascent, descent; m->px = px; m->face = aurora_mono_metrics(size, &advance, &ascent, &descent);
    if (!m->face) { m->w = 8; m->h = 16; m->base = 12; return; }
    m->w = (advance + 32) >> 6; int body = (ascent + descent + 32) >> 6, line = (size * 134 / 100 + 32) >> 6; m->h = line > body ? body : line; if (m->h < (size >> 6)) m->h = size >> 6; m->base = (m->h - body) / 2 + ((ascent + 32) >> 6); if (m->w < 1) m->w = 1;
}
void ui_phys_fill(int x, int y, int w, int h, uint32_t color) {
    if (!canvas_get()) return; if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; } if (x + w > cw) w = cw - x; if (y + h > ch) h = ch - y;
    for (int j = 0; j < h; j++) { uint32_t* row = canvas + (size_t)(y + j) * cw + x; for (int i = 0; i < w; i++) row[i] = color; }
}
/* Lines and blocks are drawn, not taken from a font, so that they join. */
static bool box_char(const struct ui_mono* m, int x, int y, uint32_t cp, uint32_t color) {
    int w = m->w, h = m->h, t = h / 14 < 1 ? 1 : h / 14, mx = x + (w - t) / 2, my = y + (h - t) / 2;
    if (cp >= 0x2580 && cp <= 0x259F) {
        if (cp == 0x2580) ui_phys_fill(x, y, w, h / 2, color); else if (cp <= 0x2588) { int k = h * (int)(cp - 0x2580) / 8; ui_phys_fill(x, y + h - k, w, k, color); } else if (cp <= 0x258F) ui_phys_fill(x, y, w * (int)(0x2590 - cp) / 8, h, color); else if (cp == 0x2590) ui_phys_fill(x + w / 2, y, w - w / 2, h, color);
        else if (cp <= 0x2593) { if (!canvas_get()) return true; unsigned a = (cp - 0x2590) * 64; for (int j = y; j < y + h && j < ch; j++) for (int i = x; i < x + w && i < cw; i++) if (i >= 0 && j >= 0) canvas[(size_t)j * cw + i] = mix(canvas[(size_t)j * cw + i], color, a); }
        else if (cp == 0x2594) ui_phys_fill(x, y, w, h / 8 < 1 ? 1 : h / 8, color); else if (cp == 0x2595) ui_phys_fill(x + w - w / 8 - 1, y, w / 8 + 1, h, color);
        else { static const uint8_t quads[] = {4, 8, 1, 13, 9, 7, 11, 2, 6, 14}; int q = quads[cp - 0x2596]; if (q & 1) ui_phys_fill(x, y, w / 2, h / 2, color); if (q & 2) ui_phys_fill(x + w / 2, y, w - w / 2, h / 2, color); if (q & 4) ui_phys_fill(x, y + h / 2, w / 2, h - h / 2, color); if (q & 8) ui_phys_fill(x + w / 2, y + h / 2, w - w / 2, h - h / 2, color); }
        return true;
    }
    /* arms: left, right, up, down; 1 light, 2 heavy, 3 double */
    static const struct { uint16_t cp; uint8_t l, r, u, d; } arms[] = {{0x2500, 1, 1, 0, 0}, {0x2501, 2, 2, 0, 0}, {0x2502, 0, 0, 1, 1}, {0x2503, 0, 0, 2, 2}, {0x250C, 0, 1, 0, 1}, {0x250F, 0, 2, 0, 2}, {0x2510, 1, 0, 0, 1}, {0x2513, 2, 0, 0, 2}, {0x2514, 0, 1, 1, 0}, {0x2517, 0, 2, 2, 0}, {0x2518, 1, 0, 1, 0}, {0x251B, 2, 0, 2, 0}, {0x251C, 0, 1, 1, 1}, {0x2523, 0, 2, 2, 2}, {0x2524, 1, 0, 1, 1}, {0x252B, 2, 0, 2, 2}, {0x252C, 1, 1, 0, 1}, {0x2533, 2, 2, 0, 2}, {0x2534, 1, 1, 1, 0}, {0x253B, 2, 2, 2, 0}, {0x253C, 1, 1, 1, 1}, {0x254B, 2, 2, 2, 2},
        {0x2550, 3, 3, 0, 0}, {0x2551, 0, 0, 3, 3}, {0x2554, 0, 3, 0, 3}, {0x2557, 3, 0, 0, 3}, {0x255A, 0, 3, 3, 0}, {0x255D, 3, 0, 3, 0}, {0x2560, 0, 3, 3, 3}, {0x2563, 3, 0, 3, 3}, {0x2566, 3, 3, 0, 3}, {0x2569, 3, 3, 3, 0}, {0x256C, 3, 3, 3, 3}, {0x256D, 0, 1, 0, 1}, {0x256E, 1, 0, 0, 1}, {0x256F, 1, 0, 1, 0}, {0x2570, 0, 1, 1, 0}, {0x2574, 1, 0, 0, 0}, {0x2575, 0, 0, 1, 0}, {0x2576, 0, 1, 0, 0}, {0x2577, 0, 0, 0, 1}};
    for (unsigned i = 0; i < sizeof(arms) / sizeof(*arms); i++) if (arms[i].cp == cp) {
        int g = t + 1; const uint8_t v[4] = {arms[i].l, arms[i].r, arms[i].u, arms[i].d};
        for (int k = 0; k < 4; k++) { int kind = v[k], th = kind == 2 ? t * 2 : t; if (!kind) continue; for (int s = kind == 3 ? -1 : 0; s <= (kind == 3 ? 1 : 0); s += 2) { int o = s * g; if (k == 0) ui_phys_fill(x, my + o, mx - x + th, th, color); if (k == 1) ui_phys_fill(mx, my + o, x + w - mx, th, color); if (k == 2) ui_phys_fill(mx + o, y, th, my - y + th, color); if (k == 3) ui_phys_fill(mx + o, my, th, y + h - my, color); if (!s) break; } }
        return true;
    }
    return false;
}
void ui_mono_char(const struct ui_mono* m, int x, int y, uint32_t cp, int cells, int bold, uint32_t color) {
    if (cp <= 32 || !canvas_get()) return; if (cp >= 0x2500 && cp <= 0x259F && box_char(m, x, y, cp, color)) return;
    if (m->face) { aurora_mono_glyph(cp, text_px64(m->px), bold, x, y + m->base, m->w * cells, color, canvas, cw, ch, cw); return; }
    char s[2] = {(char)(cp < 127 ? cp : '?'), 0}; ui_text_n(x * 120 / scale, y * 120 / scale, s, 1, UF_SMALL, color);
}
