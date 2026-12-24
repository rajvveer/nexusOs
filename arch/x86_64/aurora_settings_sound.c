/* Settings > Sound: the default output and input device (aurora_sound.h: "sound", "set-sound output=ID input=ID").
 * Each list starts with "Automatic" (the device plugged in last, like a headset taking over on macOS) followed by the
 * cards that can play or record; the active device is marked. The page refreshes every 2 s, so a USB headset that is
 * plugged in or pulled out while it is open shows up at once. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aurora_settings.h"
#include "aurora_ui.h"

#define MAX_CARDS 8
struct entry { char id[16], name[40]; bool playback, capture; };
enum { OUTPUT = 1, INPUT };
static struct entry cards[MAX_CARDS]; static int count, ticks;
static char output[16], input[16], want_output[16] = "auto", want_input[16] = "auto";
static bool foreign;

static void value(const char* line, const char* key, char* out) {   /* "key=VALUE " -> VALUE (may be empty) */
    const char* p = strstr(line, key); if (!p) return;
    p += strlen(key); int n = 0; while (p[n] && p[n] != ' ' && n < 15) { out[n] = p[n]; n++; } out[n] = 0;
}
static void load(void) {
    char reply[4096];
    if (!settings_request("sound\n", reply, sizeof(reply))) { settings_message(reply); return; }
    count = 0;
    for (char* line = strtok(reply, "\n"); line; line = strtok(NULL, "\n")) {
        struct entry e; memset(&e, 0, sizeof(e)); int index, playback, capture, used = 0;
        if (count < MAX_CARDS && sscanf(line, "card %d id=%15s playback=%d capture=%d name=%n", &index, e.id, &playback, &capture, &used) == 4 && used) {
            snprintf(e.name, sizeof(e.name), "%s", line + used); e.playback = playback; e.capture = capture; cards[count++] = e;
        } else if (!strncmp(line, "output=", 7)) {
            value(line, "output=", output); value(line, " input=", input); value(line, "want_output=", want_output);
            value(line, "want_input=", want_input); char f[4] = "0"; value(line, "foreign=", f); foreign = f[0] == '1';
        }
    }
    settings_redraw();
}
static void set(const char* key, const char* value) {
    char request[96], reply[512]; snprintf(request, sizeof(request), "set-sound %s=%s\n", key, value);
    if (!settings_request(request, reply, sizeof(reply))) { char text[600]; snprintf(text, sizeof(text), "This could not be changed: %s", reply); settings_message(text); }
    load();
}
static void enter(void) { ticks = 0; load(); }
/* The choices of one direction: Automatic (index 0), then the cards (index + 1). */
static int choices(int x, int y, int w, bool capture, const char* want, const char* active) {
    int rows = 1; const char* now = NULL; for (int i = 0; i < count; i++) { rows += capture ? cards[i].capture : cards[i].playback; if (!strcmp(cards[i].id, active)) now = cards[i].name; }
    y = set_head(x, y, w, capture ? "Microphone" : "Speakers and headphones", NULL); ui_card(x, y, w, rows * SET_ROW); char text[120];
    for (int i = -1; i < count; i++) {
        if (i >= 0 && (capture ? !cards[i].capture : !cards[i].playback)) continue;
        int id = UI_ID(capture ? INPUT : OUTPUT, i + 1); bool on = i < 0 ? !strcmp(want, "auto") : !strcmp(want, cards[i].id), used = i >= 0 && !strcmp(cards[i].id, active);
        ui_hot(id, x, y, w, SET_ROW); if (ui_over(id)) ui_tint(x + 4, y + 4, w - 8, SET_ROW - 8, 9, 0xFFFFFF, 12); if (i >= 0) set_line(x + 40, y, w - 40);
        set_badge(x + 16, y + 11, 28, i < 0 ? G_RESTORE : capture ? G_MIC : G_VOLUME, i < 0 ? 0x5E5CE6 : used ? 0x34C759 : 0x64697A);
        if (i < 0) snprintf(text, sizeof(text), now ? "The one plugged in last, now %.60s" : "The one plugged in last", now);
        set_row(x + 40, y, w - 40, SET_ROW, i < 0 ? "Automatic" : cards[i].name, i < 0 ? text : used ? "In use" : NULL, 30); if (on) ui_glyph(G_CHECK, x + w - 36, y + 16, 18, ui_shade(ui_accent, 20)); ui_note_button(x, y, w, SET_ROW, i < 0 ? "Automatic" : cards[i].name); y += SET_ROW;
    }
    return y;
}
static int draw(int x, int y, int w) {
    if (!count) { ui_empty(x + w / 2, y + 150, G_MUTE, "No sound device", "Plug in a headset or a USB sound card and it appears here."); return y + 260; }
    y = choices(x, y, w, false, want_output, output) + SET_GAP; y = choices(x, y, w, true, want_input, input) + 14;
    return set_note(x, y, w, foreign ? G_WARN : G_INFO, foreign ? UI_ORANGE : UI_FAINT, foreign ? "/etc/asound.conf was written by hand, so these choices are not used." : "Programs that are already playing keep their device until they are started again. The volume is set in each program and on the PC.");
}
static void click(int id, int x, int y) {
    (void)x; (void)y; int i = UI_INDEX(id) - 1; if (UI_KIND(id) != OUTPUT && UI_KIND(id) != INPUT) return;
    if (i < count) set(UI_KIND(id) == INPUT ? "input" : "output", i < 0 ? "auto" : cards[i].id);
}
static bool tick(void) { if (++ticks % 40 == 0) load(); return false; }
const struct settings_page settings_sound = {"sound", "Sound", G_VOLUME, 0xFF6B81, "speaker headphones microphone volume audio output input", enter, NULL, draw, NULL, click, NULL, NULL, tick};
