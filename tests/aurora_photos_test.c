/* Aurora Photos: the real application on a window host in memory (aurora_app_host.h): decoding (PNG with transparency,
 * JPEG turned by its EXIF data, BMP), damaged files, viewing, zoom, turning, the library, deleting.
 * Run by tests/test_aurora_photos.py, which makes the pictures. */
#define HOST_RECORDS_STARTS
#include "aurora_app_host.h"
#include "../arch/x86_64/aurora_photos.c"

static uint32_t shown(int x, int y) { return host.pixels[y * host.w + x] & 0xFFFFFF; }      /* as painted, at 100 % scale */
static uint32_t pixel(const struct picture* p, int x, int y) { return p->pixels[y * p->w + x]; }
static struct slot* loaded(void) { struct slot* s = NULL; h_settle((s = get(current, 0)) && s->state >= 3); h_frame(); return s; }
static void open_child(void (*test)(void)) {     /* one application per process, as in real life */
    fflush(stdout); pid_t pid = fork(); assert(pid >= 0); if (!pid) { test(); fflush(stdout); _exit(0); }
    int status; assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}
static void viewing_test(void) {
    assert(photos_app_open("/pictures/01.png") >= 0); struct slot* s = loaded(); if (s->state != 3) fprintf(stderr, "PNG failed: %s\n", s->error); assert(s->state == 3 && count == 3 && current == 0 && viewing);
    const struct picture* p = &s->level[0]; assert(p->w == 800 && p->h == 400 && pixel(p, 0, 0) == 0xFFFF0000 && pixel(p, 799, 0) == 0xFF00FF00 && pixel(p, 799, 399) == 0xFF0000FF && !(pixel(p, 0, 399) >> 24));
    int cx = stage_x + stage_w / 2, cy = stage_y + stage_h / 2; assert(fitted && zoom <= 1 && zoom > .5); h_step(); int dx = (int)(200 * zoom), dy = (int)(100 * zoom);
    host.px = cx; host.py = 5; h_frame(); assert(shown(cx - dx, cy - dy) == 0xFF0000 && shown(cx + dx, cy - dy) == 0x00FF00 && shown(cx + dx, cy + dy) == 0x0000FF); uint32_t board = shown(cx - dx, cy + dy); assert(board == 0x2A2C31 || board == 0x232529);
    h_key(XKB_KEY_r, 0); p = &get(current, 0)->level[0]; assert(p->w == 400 && p->h == 800 && pixel(p, 399, 0) == 0xFFFF0000 && !(pixel(p, 0, 0) >> 24)); h_key(XKB_KEY_R, APP_SHIFT); p = &get(current, 0)->level[0]; assert(p->w == 800 && pixel(p, 0, 0) == 0xFFFF0000);
    host.hooks->wheel(cx, cy, 0, -700); h_frame(); assert(!fitted && zoom > 3); h_drag_to(cx, cy, cx + 100, cy + 60); assert(pan_x > 50 && pan_y > 30); for (int i = 0; i < 8; i++) h_drag_to(cx, cy, cx + 400, cy + 200);
    assert(pan_x <= (800 * zoom - stage_w) / 2 + 1 && pan_y <= (400 * zoom - stage_h) / 2 + 1); h_key(XKB_KEY_Escape, 0); assert(fitted && viewing && !pan_x && !pan_y);      /* never dragged out of sight */
    h_key(XKB_KEY_Right, 0); s = loaded(); p = &s->level[0]; if (s->state != 3) fprintf(stderr, "JPEG failed: %s\n", s->error); assert(s->state == 3 && current == 1 && p->w == 32 && p->h == 48 && (pixel(p, 12, 4) & 0xFF0000) > 0xE00000);
    h_key(XKB_KEY_Right, 0); s = loaded(); assert(s->state == 3 && current == 2 && pixel(&s->level[0], 1, 1) == 0xFF103050); h_key(XKB_KEY_Right, 0); assert(!current); h_key(XKB_KEY_Left, 0); assert(current == 2); h_press(UI_ID(FILM, 0)); assert(!current);
    h_key(XKB_KEY_i, 0); assert(info); h_frame(); h_key(XKB_KEY_i, 0); h_key(XKB_KEY_space, 0); assert(slides); h_settle(current == 1); h_press(STAGE << 16); h_key(XKB_KEY_space, 0); h_key(XKB_KEY_Escape, 0); assert(!viewing && library); host_close();
}
static void damaged(void) {
    assert(photos_app_open("/bad/truncated.png") >= 0); assert(count == 3);
    for (int i = 0; i < 3; i++) { struct slot* s = loaded(); assert(s->state == 4 && s->error[0] && !s->levels); h_key(XKB_KEY_Right, 0); } host_close();
}
static void nothing(void) { assert(photos_app_open("/empty") >= 0); h_step(); assert(!count && !viewing); h_key(XKB_KEY_Right, 0); h_key(XKB_KEY_Delete, 0); h_key(XKB_KEY_Return, 0); h_step(); host_close(); }
static void library_test(void) {
    char home[] = "/tmp/photos-XXXXXX", to[PATH_MAX]; assert(mkdtemp(home) && !setenv("HOME", home, 1)); unsetenv("XDG_DATA_HOME"); snprintf(to, sizeof(to), "%s/Pictures", home); assert(!mkdir(to, 0700)); snprintf(to, sizeof(to), "%s/Pictures/deep", home); assert(!mkdir(to, 0700));
    static const char* const from[3] = {"/pictures/01.png", "/pictures/02.jpg", "/pictures/03.bmp"}; char last[PATH_MAX] = "";
    for (int i = 0; i < 3; i++) { snprintf(last, sizeof(last), "%s/Pictures/%s%s", home, i == 2 ? "deep" : "", from[i] + 9); FILE *a = fopen(from[i], "re"), *b = fopen(last, "we"); assert(a && b); int c; while ((c = getc(a)) != EOF) putc(c, b); fclose(a); assert(!fclose(b)); }
    assert(photos_app_open(NULL) >= 0); assert(count == 3 && !viewing); h_settle(!thumbs_busy()); h_frame(); int gone = -1; for (int i = 0; i < count; i++) if (!strcmp(shots[i].path, last)) gone = i; assert(gone >= 0);
    h_press(UI_ID(TILE, gone)); assert(current == gone && viewing); h_key(XKB_KEY_Escape, 0); assert(current == gone && !viewing); h_key(XKB_KEY_Delete, 0); assert(ui_asking()); h_key(XKB_KEY_Escape, 0); assert(count == 3); h_key(XKB_KEY_Delete, 0); h_type("\n"); assert(count == 2 && access(last, F_OK));
    h_press(UI_ID(TILE, 0)); assert(viewing && !current); assert(loaded()->state == 3); h_press(BACK << 16); assert(!viewing); host_close();
}
int main(void) { open_child(viewing_test); open_child(damaged); open_child(nothing); open_child(library_test); puts("AURORA PHOTOS TEST PASSED"); return 0; }
