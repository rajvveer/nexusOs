/* Archive Utility (aurora-app archive): the window and the command-line modes of aurora_archive.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "aurora_apps2.h"
#include "aurora_archive.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

static void report(const char* what, const char* where, bool ok, const struct aurora_archive_result* r) {
    printf("[64] AURORA ARCHIVE %s ok=%d files=%lu dirs=%lu links=%lu refused=%lu bytes=%llu %s=%s note=%s\n", what, ok, r->files, r->dirs, r->links,
           r->refused, r->bytes, !strcmp(what, "CREATED") ? "path" : "to", where, r->note[0] ? r->note : "-");
    fflush(stdout);
}
static void print_entry(void* data, const char* name, unsigned long long size, bool directory) { (void)data; printf("%s%s %llu\n", name, directory && name[0] && name[strlen(name) - 1] != '/' ? "/" : "", size); }
int aurora_archive_cli(int argc, char** argv) {   /* argv[0] = "archive" */
    struct aurora_archive_result r;
    if (argc >= 3 && !strcmp(argv[1], "--extract")) {
        char target[PATH_MAX];
        if (argc == 5 && !strcmp(argv[3], "--to")) snprintf(target, sizeof(target), "%s", argv[4]);
        else if (argc != 3 || !aurora_archive_target(argv[2], target, sizeof(target))) { fprintf(stderr, "aurora-app archive --extract ARCHIVE [--to FOLDER]\n"); return 2; }
        bool ok = aurora_archive_extract(argv[2], target, &r); report("EXTRACTED", target, ok, &r); return ok ? 0 : 1;
    }
    if (argc >= 4 && !strcmp(argv[1], "--compress")) {
        bool ok = aurora_archive_create(argv[2], (const char* const*)argv + 3, argc - 3, &r); report("CREATED", argv[2], ok, &r); return ok ? 0 : 1;
    }
    if (argc == 3 && !strcmp(argv[1], "--list")) {
        bool ok = aurora_archive_list(argv[2], print_entry, NULL, &r); printf("[64] AURORA ARCHIVE LISTED ok=%d note=%s\n", ok, r.note[0] ? r.note : "-"); return ok ? 0 : 1;
    }
    return -1;
}

/* ---------------------------------------------------------------- the window */
struct item { char* name; unsigned long long size; bool dir; };
static struct item* items; static size_t item_count, item_cap;
static char archive[PATH_MAX], status_text[300], extracted_to[PATH_MAX];
static int scroll_top, rows = 1;
static void collect(void* data, const char* name, unsigned long long size, bool directory) {
    (void)data; if (item_count >= 20000) return;
    if (item_count == item_cap) { size_t cap = item_cap ? item_cap * 2 : 256; struct item* m = realloc(items, cap * sizeof(*m)); if (!m) return; items = m; item_cap = cap; }
    items[item_count].name = strdup(name); items[item_count].size = size; items[item_count].dir = directory; if (items[item_count].name) item_count++;
}
static void extract_all(void) {
    if (!archive[0]) return;
    char target[PATH_MAX]; if (!aurora_archive_target(archive, target, sizeof(target))) { snprintf(status_text, sizeof(status_text), "Cannot create a folder next to the archive: %s", strerror(errno)); return; }
    struct aurora_archive_result r; bool ok = aurora_archive_extract(archive, target, &r); report("EXTRACTED", target, ok, &r);
    snprintf(extracted_to, sizeof(extracted_to), "%s", target);
    if (ok) snprintf(status_text, sizeof(status_text), "Extracted %lu files to %.150s%s%.80s", r.files, target, r.refused ? " - refused: " : "", r.refused ? r.note : "");
    else snprintf(status_text, sizeof(status_text), "Extraction failed: %.200s", r.note);
}
static void open_folder(void) {
    if (!extracted_to[0]) return; pid_t pid = fork();
    if (!pid) { aurora_child_disconnect(); execl("/bin/aurora-app", "aurora-app", "files", extracted_to, (char*)NULL); _exit(127); }
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int x, y, w, h; window_content_px(id, &x, &y, &w, &h); appui_px_fill(x, y, w, h, APPUI_BG);
    if (!archive[0]) {
        appui_px_text_c(x + w / 2, y + h / 2 - 30, "Archive Utility", APPUI_F_TITLE, APPUI_TEXT);
        appui_px_text_c(x + w / 2, y + h / 2 + 4, "Open a .zip, .tar, .tar.gz, .tar.xz or .tar.zst from Files, or select items", APPUI_F_BODY, APPUI_SUBTLE);
        appui_px_text_c(x + w / 2, y + h / 2 + 26, "there and choose Compress.", APPUI_F_BODY, APPUI_SUBTLE);
        return;
    }
    appui_px_button(x + 12, y + 8, 120, 30, "Extract All", true); appui_px_button(x + 142, y + 8, 130, 30, "Show in Files", false);
    const char* base = strrchr(archive, '/'); appui_px_text(x + 286, y + 14, base ? base + 1 : archive, APPUI_F_BOLD, APPUI_TEXT);
    appui_px_sep(x, y + 46, w); rows = (h - 46 - 34) / 24; if (rows < 1) rows = 1;
    for (int r = 0; r < rows && (size_t)(scroll_top + r) < item_count; r++) {
        const struct item* it = &items[scroll_top + r]; int ry = y + 52 + r * 24;
        ui_icon(it->dir ? ICON_FOLDER : ICON_NOTES, x + 14, ry, 18); appui_px_text(x + 40, ry + 2, it->name, APPUI_F_BODY, APPUI_TEXT);
        if (!it->dir) { char size[32]; if (it->size >= 1 << 20) snprintf(size, sizeof(size), "%.1f MB", it->size / 1048576.0); else snprintf(size, sizeof(size), "%llu bytes", it->size); appui_px_text_r(x + w - 16, ry + 2, size, APPUI_F_SMALL, APPUI_SUBTLE); }
    }
    appui_px_sep(x, y + h - 30, w); appui_px_text(x + 12, y + h - 24, status_text, APPUI_F_SMALL, APPUI_SUBTLE);
}
static void key(int id, char k) { (void)id; unsigned char u = (unsigned char)k; if (u == 0x81 && (size_t)(scroll_top + rows) < item_count) scroll_top++; if (u == 0x80 && scroll_top) scroll_top--; if (k == '\n') extract_all(); if (k == 27) window_destroy(0); }
static void click(int id, int x, int y) { (void)id; if (y >= 8 && y < 38) { if (x >= 12 && x < 132) extract_all(); else if (x >= 142 && x < 272) open_folder(); } }
static void scroll(int dir) { scroll_top += dir; if (scroll_top < 0) scroll_top = 0; if ((size_t)scroll_top >= item_count) scroll_top = item_count ? (int)item_count - 1 : 0; }
int aurora_archive_open(int argc, char** argv) {
    if (argc >= 1 && realpath(argv[0], archive)) {
        struct aurora_archive_result r; bool ok = aurora_archive_list(archive, collect, NULL, &r);
        if (ok) snprintf(status_text, sizeof(status_text), "%zu items. Enter or Extract All extracts next to the archive.", item_count);
        else snprintf(status_text, sizeof(status_text), "Cannot read this archive: %.200s", r.note);
        printf("[64] AURORA ARCHIVE OPEN items=%zu ok=%d path=%s\n", item_count, ok, archive); fflush(stdout);
    }
    aurora_app_set_scroll(scroll);
    int id = window_create("Archive Utility", 0, 0, 90, 30, draw, key); if (id >= 0) window_set_on_click(id, click);
    return id;
}
