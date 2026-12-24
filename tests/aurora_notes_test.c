/* Aurora Notes: the real application on a window host in memory (aurora_app_host.h): editing, undo, search and replace,
 * one text file, and the notebook. Faults while saving: aurora_backend_test.c. Run by tests/test_aurora_notes.py. */
#define HOST_RECORDS_STARTS
#include "aurora_app_host.h"
#include "../arch/x86_64/aurora_notes.c"

static void expect(const char* text) { if (area.len != strlen(text) || memcmp(area.text, text, area.len)) { fprintf(stderr, "text is \"%.*s\", expected \"%s\"\n", (int)area.len, area.text, text); abort(); } assert(area.cursor <= area.len && area.anchor <= area.len); }
static void on_disk(const char* path, const char* text) { struct text_file f; size_t n; char* s = text_file_load(&f, path, &n); assert(s && f.existed && n == strlen(text) && !strcmp(s, text)); free(s); }
static void write_file(const char* path, const char* text) { FILE* f = fopen(path, "we"); assert(f && fputs(text, f) >= 0 && !fclose(f)); }
static void at_line(int line, size_t anchor, size_t cursor) { if (area.anchor != anchor || area.cursor != cursor) { fprintf(stderr, "line %d: selection %zu..%zu, expected %zu..%zu\n", line, area.anchor, area.cursor, anchor, cursor); abort(); } }
#define at(anchor, cursor) at_line(__LINE__, anchor, cursor)

static void apart(void) { h_key(XKB_KEY_Left, 0); h_key(XKB_KEY_Right, 0); }      /* what is typed next is a change of its own to undo */

static void typing(void) {
    expect("test"); h_key(XKB_KEY_a, APP_CTRL); h_type("\xe0\xa4\xa8"); h_type("\xf0\x9f\x98\x80"); assert(area.len == 7); h_key(XKB_KEY_Left, 0); at(3, 3);       /* whole characters */
    h_key(XKB_KEY_BackSpace, 0); assert(area.len == 4 && area.cursor == 0); h_key(XKB_KEY_Delete, 0); expect("");
    while (area.undo_at) h_key(XKB_KEY_z, APP_CTRL); expect("test"); assert(!dirty() || area.version);
    h_key(XKB_KEY_Home, APP_CTRL); h_type("one\ntwo "); expect("one\ntwo test"); h_key(XKB_KEY_s, APP_CTRL); assert(!dirty()); on_disk(file.path, "one\ntwo test");
    apart(); h_type("x"); assert(dirty()); h_key(XKB_KEY_z, APP_CTRL); expect("one\ntwo test"); h_key(XKB_KEY_y, APP_CTRL); expect("one\ntwo xtest");
    h_key(XKB_KEY_z, APP_CTRL); h_type("!"); h_key(XKB_KEY_y, APP_CTRL); expect("one\ntwo !test");             /* a new change ends the redo branch */
    h_press(UNDO << 16); expect("one\ntwo test"); h_press(UI_ID(UNDO, 1)); expect("one\ntwo !test"); h_press(SAVE << 16); on_disk(file.path, "one\ntwo !test");
}
static void selecting(void) {
    h_key(XKB_KEY_a, APP_CTRL); h_type("abc def\nxy\n12345678"); h_key(XKB_KEY_Home, APP_CTRL);
    h_key(XKB_KEY_Right, APP_CTRL); assert(area.cursor == 4 || area.cursor == 3); h_key(XKB_KEY_End, 0); at(7, 7); h_key(XKB_KEY_Down, 0); at(10, 10);
    h_key(XKB_KEY_Down, 0); assert(area.cursor > 14 && area.cursor < 19); h_key(XKB_KEY_Home, APP_CTRL); at(0, 0);      /* the wished column stays */
    h_key(XKB_KEY_Right, APP_SHIFT); h_key(XKB_KEY_Right, APP_SHIFT); at(0, 2); h_key(XKB_KEY_c, APP_CTRL); assert(host.clipboard_size == 2 && !memcmp(host.clipboard, "ab", 2));
    h_key(XKB_KEY_End, APP_CTRL); h_key(XKB_KEY_v, APP_CTRL); expect("abc def\nxy\n12345678ab"); h_key(XKB_KEY_a, APP_CTRL); h_key(XKB_KEY_x, APP_CTRL); expect(""); h_key(XKB_KEY_v, APP_CTRL); expect("abc def\nxy\n12345678ab");
    h_drag_to(area.x + 3, area.y + 12, area.x + area.w - 20, area.y + 12); at(0, 7);                           /* with the mouse, one row */
    host.clicks = 2; h_press_at(area.x + 4, area.y + 12); host.clicks = 1; at(0, 3);                           /* a double click takes the word */
    h_key(XKB_KEY_Escape, 0); assert(area.anchor == area.cursor);
}
static void searching(void) {
    h_key(XKB_KEY_a, APP_CTRL); h_type("Hello\nthere\nhELLo"); h_key(XKB_KEY_Home, APP_CTRL); h_key(XKB_KEY_f, APP_CTRL); assert(finding && focus == FINDING);
    h_type("hell"); assert(match_count == 2 && match_at == 1); h_type("\n"); assert(match_at == 2); h_press(UI_ID(FIND_STEP, 1)); assert(match_at == 1); h_press(UI_ID(FIND_STEP, 0)); assert(match_at == 2);
    h_type("x"); assert(!match_count); h_key(XKB_KEY_BackSpace, 0); assert(match_count == 2);
    h_key(XKB_KEY_h, APP_CTRL); assert(swapping); h_press(SWAP_TEXT << 16); h_type("J"); h_press(UI_ID(SWAP, 1)); expect("Jo\nthere\nJo"); h_key(XKB_KEY_z, APP_CTRL); expect("Hello\nthere\nhELLo");
    h_key(XKB_KEY_Escape, 0); assert(!finding && !swapping && focus == EDITOR);
}
static void one_file(const char* home) {
    char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/one.txt", home); write_file(path, "test"); assert(notes_app_open(path) >= 0); h_frame();
    typing(); selecting(); searching();
    h_key(XKB_KEY_s, APP_CTRL); write_file(path, "external"); h_type("mine"); h_key(XKB_KEY_s, APP_CTRL); assert(dirty()); on_disk(path, "external");      /* never over somebody else's change */
    window_destroy(0); h_frame(); assert(!host.closed && ui_asking()); h_key(XKB_KEY_Escape, 0); assert(!host.closed && !ui_asking()); window_destroy(0); h_frame(); h_type("\n"); assert(host.closed); on_disk(path, "external");
    host_close();
}
static void notebook_test(const char* home) {
    char path[PATH_MAX], old[PATH_MAX]; snprintf(path, sizeof(path), "%s/notes.txt", home); write_file(path, "The old single note\n");
    assert(notes_app_open(NULL) >= 0); h_frame(); assert(notebook && note_count == 1); expect("The old single note\n");
    h_key(XKB_KEY_n, APP_CTRL); expect(""); h_type("Shopping: milk/eggs\nbread"); h_settle(!dirty()); assert(note_count == 2);                          /* saved by itself, named after its title */
    snprintf(old, sizeof(old), "%s/Documents/Notes/Shopping milk eggs.txt", home); on_disk(old, "Shopping: milk/eggs\nbread");
    h_key(XKB_KEY_Home, APP_CTRL); h_key(XKB_KEY_End, APP_SHIFT); h_type("Party"); h_settle(!dirty()); snprintf(path, sizeof(path), "%s/Documents/Notes/Party.txt", home); on_disk(path, "Party\nbread"); assert(access(old, F_OK));    /* a new title renames the file */
    h_press(NEW << 16); h_settle(!dirty()); assert(note_count == 2); h_press(UI_ID(NOTE, 0)); expect("Party\nbread");                                     /* an empty note leaves nothing behind */
    h_press(SEARCH << 16); h_type("single"); int shown = 0; for (int i = 0; i < note_count; i++) shown += notes[i].shown; assert(shown == 1); h_type("\n"); expect("The old single note\n"); h_press(SEARCH_CLEAR << 16);
    for (int i = 0; i < note_count; i++) if (!strcmp(notes[i].path, path)) { h_press(UI_ID(NOTE, i)); break; } expect("Party\nbread");
    menu_pick(M_DELETE); h_frame(); assert(ui_asking()); h_type("\n"); assert(access(path, F_OK) && note_count == 1); expect("The old single note\n");
    h_key(XKB_KEY_plus, APP_CTRL); assert(area.px == 16); h_key(XKB_KEY_0, APP_CTRL); assert(area.px == 15);
    window_destroy(0); assert(host.closed); host_close();
}
int main(void) {
    char home[] = "/tmp/notes-XXXXXX"; assert(mkdtemp(home) && !setenv("HOME", home, 1)); unsetenv("XDG_DATA_HOME");
    pid_t pid = fork(); assert(pid >= 0); if (!pid) { one_file(home); fflush(stdout); _exit(0); }        /* the application is made to be opened once per process */
    int status; assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    notebook_test(home); puts("AURORA NOTES TEST PASSED"); fflush(stdout); return 0;
}
