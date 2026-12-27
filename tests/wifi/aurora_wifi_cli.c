/* The Aurora Network app's Wi-Fi logic (arch/x86_64/aurora_wifi.c) without the desktop: the same control-socket client,
 * saved-network handling and boot reconnection, linked with no-op drawing calls (aurora_ui.h, aurora_settings.h) so
 * tests/test_x64_wifi.py can run it on a headless disk.
 * Usage: aurora_wifi_cli status|scan|saved|connect SSID [PASSPHRASE]|forget SSID|--boot */
#include <string.h>
#include <time.h>
#include "../../arch/x86_64/aurora_host.h"
#include "../../arch/x86_64/aurora_settings.h"
#include "../../arch/x86_64/aurora_ui.h"
#pragma clang diagnostic ignored "-Wunused-parameter"
int aurora_wifi_cli(int argc, char** argv);
void aurora_wifi_boot(void);
uint64_t app_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
void set_badge(int x, int y, int size, int glyph, uint32_t color) { }
int set_head(int x, int y, int w, const char* title, const char* text) { return 0; }
void set_line(int x, int y, int w) { }
int set_note(int x, int y, int w, int glyph, uint32_t color, const char* text) { return 0; }
void set_row(int x, int y, int w, int h, const char* label, const char* detail, int room) { }
void settings_message(const char* text) { }
void ui_ask(const char* title, const char* text, const char* yes, int flags, void (*done)(bool yes)) { }
void ui_box(int x, int y, int w, int h, int r, uint32_t color) { }
void ui_button(int id, int x, int y, int w, int h, const char* label, int glyph, int flags) { }
int ui_button_w(const char* label, int glyph) { return 0; }
void ui_card(int x, int y, int w, int h) { }
void ui_edit_click(struct ui_edit* e, int id, int x) { }
bool ui_edit_key(struct ui_edit* e, uint32_t sym, unsigned mods, const char* utf8) { return 0; }
void ui_empty(int cx, int cy, int glyph, const char* title, const char* text) { }
void ui_entry(int id, int x, int y, int w, int h, struct ui_edit* e, bool focused, const char* placeholder, int glyph, int flags) { }
void ui_glyph(int glyph, int x, int y, int size, uint32_t color) { }
void ui_hot(int id, int x, int y, int w, int h) { }
void ui_icon_button(int id, int x, int y, int size, int glyph, int flags, const char* tip) { }
uint32_t ui_mix_colors(uint32_t a, uint32_t b, int alpha) { return 0; }
void ui_note_button(int x, int y, int w, int h, const char* label) { }
bool ui_over(int id) { return 0; }
void ui_tint(int x, int y, int w, int h, int r, uint32_t color, int alpha) { }
void ui_txt_c(int cx, int cy, const char* s, int px, int bold, uint32_t color) { }
int ui_txt_fit(int x, int cy, int w, const char* s, int px, int bold, uint32_t color) { return 0; }
int main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "--boot")) { aurora_wifi_boot(); return 0; }
    return aurora_wifi_cli(argc - 1, argv + 1);
}
