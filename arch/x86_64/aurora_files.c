/* Files: folders as a list or as icons with thumbnails, a sidebar with the user's folders and the drives, live search (here,
 * below, inside text files), several selected items, copy and move with progress, drag and drop onto folders, the Trash
 * (aurora_trash.h), archives, undo.
 *
 * Work that can take long (copying, extracting, deleting) runs in a child process that shares a progress record; the
 * window stays usable meanwhile. Nothing here ever replaces an existing item: a copy gets a free name instead. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "aurora_launch.h"
#include "aurora_pictures.h"
#include "aurora_places.h"
#include "aurora_filekit.h"
#include "aurora_file_ops.h"
#include "aurora_archive.h"
#include "aurora_file_types.h"
#include "aurora_trash.h"
#include "aurora_steam.h"
#include "privileged.h"
#include "../../kernel/window.h"
extern void aurora_child_disconnect(void);

enum { SIDE = 1, BACK, CRUMB, LOCATION, SEARCH, SEARCH_CLEAR, VIEW, MORE, COLUMN, ITEM, BLANK, BAR, SCOPE, CANCEL, EMPTY, PANEL, OWN_TRASH, PANEL_ACT, NEW };
enum { SIDE_W = 200, PANEL_W = 256, STATUS_H = 30, COLUMNS_H = 30, ROW_H = 34, SCOPE_H = 44, CELL_W = 116, CELL_H = 122, ITEM_LIMIT = 60000, HISTORY = 64 };
enum { BY_NAME, BY_DATE, BY_SIZE, BY_KIND };
struct item { char* name; const char* leaf; char* origin; int64_t size, when; mode_t mode; bool folder, link, marked; uint8_t kind; };
struct visit { char* folder; char* leaf; int scroll; };

static char folder[PATH_MAX];
static struct item* items; static int item_count, item_room, current = -1, anchor = -1; static bool limited;
static struct visit visits[HISTORY]; static int visit_at, visit_count;
static int view, order_by; static bool order_down, show_hidden, show_panel, trash_shown, own_trash;      /* own_trash: a folder's .NexusTrash is shown */
static struct ui_scroll list_scroll; static struct ui_edit search, location; static bool search_focus, location_focus; static int scope;
static char message[320]; static bool message_bad; static uint64_t message_until;
static int win_w, win_h, side_w, panel_w, area_x, area_y, area_w, area_h, per_row = 1;
static struct timespec folder_time; static uint64_t polled, space_read; static char space_text[64]; static int clip_count; static char** clip_files; static bool clip_cut;
static struct { int kind, count; char* names[2][256]; } undo;     /* names[0]: as it is now, names[1]: as it was. kind 1: moved back with rename, 2: restored from the Trash */

static void say(bool bad, const char* format, ...) __attribute__((format(printf, 2, 3)));
static void say(bool bad, const char* format, ...) {
    va_list list; va_start(list, format); vsnprintf(message, sizeof(message), format, list); va_end(list); message_bad = bad; message_until = app_ms() + (bad ? 9000 : 5000);
    printf("[64] AURORA FILES %s\n", message); fflush(stdout); app_redraw();
}
static void fail(const char* what) {
    int e = errno; const char* why = e == EEXIST ? "an item with this name is already there" : e == EACCES || e == EPERM ? "you do not have permission" : e == ENOSPC ? "the disk is full" : e == EROFS ? "the disk is read-only" :
        e == ENOTSUP ? "this kind of file is not supported" : e == EBADMSG ? "the archive is damaged" : e == ENOENT ? "it is no longer there" : e == ECANCELED ? "cancelled" : strerror(e); say(true, "%s: %s.", what, why);
}

/* ---- preferences ---- */
static void settings_path(char* out, size_t n) { snprintf(out, n, "%s/.config/aurora", file_home()); mkdir(out, 0700); strncat(out, "/files.conf", n - strlen(out) - 1); }
static void settings_load(void) { char path[PATH_MAX], line[64]; settings_path(path, sizeof(path)); FILE* f = fopen(path, "re"); if (!f) return; while (fgets(line, sizeof(line), f)) { int v; if (sscanf(line, "view=%d", &v) == 1) view = v == 1; if (sscanf(line, "order=%d", &v) == 1 && v >= 0 && v < 4) order_by = v; if (sscanf(line, "down=%d", &v) == 1) order_down = v; if (sscanf(line, "hidden=%d", &v) == 1) show_hidden = v; if (sscanf(line, "panel=%d", &v) == 1) show_panel = v; } fclose(f); }
static void settings_save(void) { char path[PATH_MAX]; settings_path(path, sizeof(path)); FILE* f = fopen(path, "we"); if (!f) return; fprintf(f, "view=%d\norder=%d\ndown=%d\nhidden=%d\npanel=%d\n", view, order_by, order_down, show_hidden, show_panel); fclose(f); }

/* ---- the items of a folder ---- */
static void full_path(const struct item* i, char* out) { snprintf(out, PATH_MAX, "%s%s%s", folder, folder[1] ? "/" : "", i->name); }
static void items_free(struct item* list, int n) { for (int i = 0; i < n; i++) { free(list[i].name); free(list[i].origin); } free(list); }
static int compare(const void* a, const void* b) {
    const struct item *x = a, *y = b; if (x->folder != y->folder) return x->folder ? -1 : 1;
    int c = 0; if (order_by == BY_DATE) c = (x->when < y->when) - (x->when > y->when); else if (order_by == BY_SIZE) c = (x->size < y->size) - (x->size > y->size); else if (order_by == BY_KIND) c = (int)x->kind - (int)y->kind ? (int)x->kind - (int)y->kind : strcasecmp(strrchr(x->leaf, '.') ? strrchr(x->leaf, '.') : "", strrchr(y->leaf, '.') ? strrchr(y->leaf, '.') : "");
    if (!c) c = file_order(x->leaf, y->leaf); if (!c) c = strcmp(x->name, y->name); return order_down ? -c : c;
}
static void sort_items(void) {
    char* at = current >= 0 && current < item_count ? items[current].name : NULL; if (item_count > 1) qsort(items, (size_t)item_count, sizeof(*items), compare);
    if (at) for (int i = 0; i < item_count; i++) if (items[i].name == at) { current = i; break; }
    anchor = current;
}
static void describe(struct item* i, int dir, const char* path) {
    struct stat st = {0}, target; i->link = false; if (fstatat(dir, path, &st, AT_SYMLINK_NOFOLLOW)) st.st_mode = S_IFREG; if (S_ISLNK(st.st_mode)) { i->link = true; if (!fstatat(dir, path, &target, 0)) st = target; }
    i->mode = st.st_mode; i->folder = S_ISDIR(st.st_mode); i->size = i->folder ? -1 : (int64_t)st.st_size; i->when = (int64_t)st.st_mtime; i->kind = (uint8_t)file_kind(i->leaf, st.st_mode);
}
static struct item* add_item(int dir, const char* path, const char* name) {
    if (item_count >= ITEM_LIMIT) { limited = true; return NULL; }
    if (item_count == item_room) { int room = item_room ? item_room * 2 : 128; struct item* p = realloc(items, (size_t)room * sizeof(*p)); if (!p) { limited = true; return NULL; } items = p; item_room = room; }
    struct item* i = &items[item_count]; memset(i, 0, sizeof(*i)); i->name = strdup(name); if (!i->name) return NULL; const char* slash = strrchr(i->name, '/'); i->leaf = slash ? slash + 1 : i->name; describe(i, dir, path); item_count++; return i;
}
static struct { char names[64][64]; int n; } hidden;      /* the folder's .hidden file */
static void hidden_read(int dir) { hidden.n = 0; int fd = openat(dir, ".hidden", O_RDONLY | O_CLOEXEC | O_NOFOLLOW); if (fd < 0) return; FILE* f = fdopen(fd, "r"); if (!f) { close(fd); return; } while (hidden.n < 64 && fgets(hidden.names[hidden.n], 64, f)) { hidden.names[hidden.n][strcspn(hidden.names[hidden.n], "\r\n")] = 0; if (hidden.names[hidden.n][0]) hidden.n++; } fclose(f); }
static bool skipped(const char* name) { if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, AF_TRASH)) return true; if (show_hidden || trash_shown || own_trash) return false; if (name[0] == '.') return true; for (int i = 0; i < hidden.n; i++) if (!strcmp(hidden.names[i], name)) return true; return false; }
static int by_text(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
/* Reads the folder; keep: the marked items stay marked. false: the folder cannot be read, the old list stays. */
static bool read_folder(const char* target, bool keep) {
    int fd = open(target, O_RDONLY | O_DIRECTORY | O_CLOEXEC); DIR* d = fd >= 0 ? fdopendir(fd) : NULL; if (!d) { int e = errno; if (fd >= 0) close(fd); errno = e; return false; }
    struct item* old = items; int old_count = item_count; char* at = keep && current >= 0 && current < item_count ? strdup(items[current].name) : NULL; char** marked = NULL; int marks = 0;
    if (keep) { marked = malloc((size_t)(old_count + 1) * sizeof(*marked)); for (int i = 0; marked && i < old_count; i++) if (old[i].marked) marked[marks++] = old[i].name; if (marks > 1) qsort(marked, (size_t)marks, sizeof(*marked), by_text); }
    char trash[PATH_MAX], resolved[PATH_MAX]; trash_folder(trash, sizeof(trash), "files"); trash_shown = !strcmp(target, trash) || (realpath(trash, resolved) && !strcmp(target, resolved)); const char* leaf = strrchr(target, '/'); own_trash = leaf && !strcmp(leaf + 1, AF_TRASH);
    items = NULL; item_count = item_room = 0; limited = false; hidden_read(dirfd(d)); struct dirent* e;
    while ((e = readdir(d))) if (!skipped(e->d_name)) {
        struct item* i = add_item(dirfd(d), e->d_name, e->d_name); if (!i) break;
        if (trash_shown) { char origin[PATH_MAX]; int64_t when = 0; if (trash_origin(i->name, origin, &when)) { char* s = strrchr(origin, '/'); if (s) *s = 0; i->origin = strdup(origin[0] ? origin : "/"); if (when) i->when = when; } }
        if (marks) { char* key = i->name; if (bsearch(&key, marked, (size_t)marks, sizeof(*marked), by_text)) i->marked = true; }
    }
    struct stat st; if (!fstat(dirfd(d), &st)) folder_time = st.st_mtim; closedir(d); free(marked); items_free(old, old_count); current = anchor = -1; if (target != folder) snprintf(folder, sizeof(folder), "%s", target);
    if (item_count > 1) qsort(items, (size_t)item_count, sizeof(*items), compare);
    if (at) for (int i = 0; i < item_count; i++) if (!strcmp(items[i].name, at)) { current = anchor = i; break; }
    free(at); return true;
}
static int marked_count(void) { int n = 0; for (int i = 0; i < item_count; i++) n += items[i].marked; return n; }
static void mark_none(void) { for (int i = 0; i < item_count; i++) items[i].marked = false; }
static void item_rect(int i, int* x, int* y, int* w, int* h) {   /* before scrolling */
    if (view) { int cell = area_w / per_row; *x = area_x + i % per_row * cell; *y = 8 + i / per_row * CELL_H; *w = cell; *h = CELL_H; } else { *x = area_x + 8; *y = 2 + i * ROW_H; *w = area_w - 16; *h = ROW_H; }
}
static void reveal(int i) { if (i < 0 || i >= item_count) return; int x, y, w, h; item_rect(i, &x, &y, &w, &h); ui_scroll_show(&list_scroll, y - 4, y + h + 4); }
static void choose(int i, bool add) { if (!add) mark_none(); if (i < 0 || i >= item_count) return; items[i].marked = true; current = anchor = i; reveal(i); }
static void choose_name(const char* name) { for (int i = 0; i < item_count; i++) if (!strcmp(items[i].name, name)) { choose(i, false); return; } }

/* ---- search: a walk that is continued every tick, so a large tree never blocks the window ---- */
static struct { bool on; char** stack; int n, room; DIR* dir; char at[PATH_MAX]; size_t budget; int seen; } walk;
static void walk_stop(void) { if (walk.dir) closedir(walk.dir); walk.dir = NULL; while (walk.n) free(walk.stack[--walk.n]); walk.on = false; }
static void walk_push(const char* path) { if (walk.n == walk.room) { int room = walk.room ? walk.room * 2 : 64; char** p = realloc(walk.stack, (size_t)room * sizeof(*p)); if (!p) return; walk.stack = p; walk.room = room; } if ((walk.stack[walk.n] = strdup(path))) walk.n++; }
static bool walk_step(int ms) {
    uint64_t end = app_ms() + (uint64_t)ms; int before = item_count;
    while (walk.on && app_ms() < end) {
        if (!walk.dir) {
            if (!walk.n || item_count >= 5000) { limited = walk.n > 0; walk_stop(); printf("[64] AURORA FILES SEARCH text=%s scope=%d matches=%d seen=%d\n", search.text, scope, item_count, walk.seen); fflush(stdout); break; }
            char* next = walk.stack[--walk.n]; snprintf(walk.at, sizeof(walk.at), "%s", next); free(next); char full[PATH_MAX]; if (snprintf(full, sizeof(full), "%s%s%s", folder, walk.at[0] && folder[1] ? "/" : "", walk.at) >= (int)sizeof(full)) continue;
            walk.dir = opendir(walk.at[0] ? full : folder); if (!walk.dir) continue; hidden_read(dirfd(walk.dir));
        }
        for (int k = 0; k < 24; k++) {
            struct dirent* e = readdir(walk.dir); if (!e) { closedir(walk.dir); walk.dir = NULL; break; }
            if (skipped(e->d_name)) continue;
            walk.seen++; char name[PATH_MAX]; if (snprintf(name, sizeof(name), "%s%s%s", walk.at, walk.at[0] ? "/" : "", e->d_name) >= (int)sizeof(name)) continue;
            bool is_folder = e->d_type == DT_DIR; if (e->d_type == DT_UNKNOWN) { struct stat st; is_folder = !fstatat(dirfd(walk.dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) && S_ISDIR(st.st_mode); }
            if (is_folder && scope && !(folder[1] == 0 && !walk.at[0] && (!strcmp(e->d_name, "proc") || !strcmp(e->d_name, "sys") || !strcmp(e->d_name, "dev")))) walk_push(name);
            bool hit = strcasestr(e->d_name, search.text) != NULL;
            if (scope == 2) { hit = false; if (!is_folder) { char full[PATH_MAX]; size_t budget = 256 * 1024; if (snprintf(full, sizeof(full), "%s%s%s", folder, folder[1] ? "/" : "", name) < (int)sizeof(full)) hit = af_text_match(full, search.text, &budget); if (app_ms() >= end) k = 99; } }
            if (hit && !add_item(dirfd(walk.dir), e->d_name, name)) { walk_stop(); break; }
        }
    }
    if (item_count != before) { sort_items(); return true; }
    return !walk.on;
}
static void search_start(void) {
    walk_stop(); if (!search.text[0]) { read_folder(folder, false); list_scroll.pos = list_scroll.target = 0; return; }
    items_free(items, item_count); items = NULL; item_count = item_room = 0; limited = false; current = anchor = -1; list_scroll.pos = list_scroll.target = 0; walk.on = true; walk.seen = 0; walk_push(""); walk_step(12);
}
static void search_end(void) { search_focus = false; if (!search.text[0]) return; ui_edit_set(&search, ""); walk_stop(); read_folder(folder, false); list_scroll.pos = list_scroll.target = 0; }
static void reload(void) { if (search.text[0]) search_start(); else if (!read_folder(folder, true)) fail("Open folder"); space_read = 0; }

/* ---- going to other folders ---- */
static void visit_keep(struct visit* v) { free(v->folder); free(v->leaf); v->folder = strdup(folder); v->leaf = current >= 0 && current < item_count ? strdup(items[current].name) : NULL; v->scroll = (int)list_scroll.target; }
static bool go(const char* target, int step) {
    char full[PATH_MAX], resolved[PATH_MAX];
    if (step) { int to = visit_at + step; if (to < 0 || to >= visit_count) return false; target = visits[to].folder; }
    if (!target || !*target) return false;
    if (target[0] != '/') { bool home = target[0] == '~' && (!target[1] || target[1] == '/'); if (snprintf(full, sizeof(full), "%s/%s", home ? file_home() : folder, home ? target + 1 : target) >= (int)sizeof(full)) { errno = ENAMETOOLONG; fail("Open folder"); return false; } target = full; }
    if (!realpath(target, resolved)) { fail("Open folder"); return false; }
    struct visit here = {0}; visit_keep(&here); struct stat st; char* file = NULL; char kept[NAME_MAX + 1];
    if (!stat(resolved, &st) && !S_ISDIR(st.st_mode)) { file = strrchr(resolved, '/'); snprintf(kept, sizeof(kept), "%s", file + 1); if (file == resolved) file++; *file = 0; }
    bool same = !strcmp(resolved, folder); if (!read_folder(resolved, false)) { fail("Open folder"); free(here.folder); free(here.leaf); return false; }
    walk_stop(); ui_edit_set(&search, ""); search_focus = location_focus = false; list_scroll.pos = list_scroll.target = 0; message[0] = 0; space_read = 0;
    if (same && !step) { free(here.folder); free(here.leaf); } else {
        free(visits[visit_at].folder); free(visits[visit_at].leaf); visits[visit_at] = here;
        if (step) { visit_at += step; if (visits[visit_at].leaf) for (int i = 0; i < item_count; i++) if (!strcmp(items[i].name, visits[visit_at].leaf)) { items[i].marked = true; current = anchor = i; } list_scroll.pos = list_scroll.target = visits[visit_at].scroll; }
        else { if (visit_at + 1 == HISTORY) { free(visits[0].folder); free(visits[0].leaf); memmove(visits, visits + 1, (HISTORY - 1) * sizeof(*visits)); memset(&visits[HISTORY - 1], 0, sizeof(*visits)); visit_at--; } visit_at++; for (int i = visit_at; i < HISTORY; i++) { free(visits[i].folder); free(visits[i].leaf); memset(&visits[i], 0, sizeof(*visits)); } visits[visit_at].folder = strdup(folder); visit_count = visit_at + 1; }
    }
    if (file) choose_name(kept);
    const char* leaf = strrchr(folder, '/'); app_title(trash_shown ? "Trash" : !strcmp(folder, file_home()) ? "Home" : leaf && leaf[1] ? leaf + 1 : "Computer"); printf("[64] AURORA FILES FOLDER path=%s items=%d\n", folder, item_count); fflush(stdout); return true;
}
static void go_up(void) {
    if (!folder[1]) return; char parent[PATH_MAX], leaf[NAME_MAX + 1]; snprintf(parent, sizeof(parent), "%s", folder); char* s = strrchr(parent, '/'); snprintf(leaf, sizeof(leaf), "%s", s + 1); if (s == parent) s++; *s = 0;
    if (go(parent, 0)) choose_name(leaf);
}

/* ---- long work in a child process ---- */
enum work { WORK_NONE, WORK_COPY, WORK_MOVE, WORK_EXTRACT, WORK_COMPRESS, WORK_DROP };
struct record { struct af_progress progress; volatile int code; char at[NAME_MAX + 1]; size_t names; char list[65536]; };     /* list: the names made, 0-terminated */
static struct { enum work kind; pid_t pid; struct record* shared; char** sources; int count; char folder[PATH_MAX]; uint64_t since; } job;
static bool free_name(const char* dir, const char* leaf, char* out) {    /* "a.txt" -> "a (2).txt" when it exists */
    char path[PATH_MAX]; struct stat st; snprintf(out, NAME_MAX + 1, "%s", leaf); if (af_join(path, dir, out)) return false; if (lstat(path, &st)) return errno == ENOENT;
    const char* dot = strrchr(leaf, '.'); if (dot == leaf) dot = NULL; if (dot && dot - leaf > 4 && !strncasecmp(dot - 4, ".tar", 4)) dot -= 4; int stem = dot ? (int)(dot - leaf) : (int)strlen(leaf);
    for (int i = 2; i < 1000; i++) { if (snprintf(out, NAME_MAX + 1, "%.*s (%d)%s", stem, leaf, i, dot ? dot : "") > NAME_MAX || af_join(path, dir, out)) return false; if (lstat(path, &st)) return errno == ENOENT; }
    errno = EEXIST; return false;
}
static uint64_t tree_size(const char* path, int depth) {
    struct stat st; if (depth > 48 || lstat(path, &st)) return 0; if (!S_ISDIR(st.st_mode)) return S_ISREG(st.st_mode) ? (uint64_t)st.st_size : 0;
    uint64_t sum = 0; DIR* d = opendir(path); if (!d) return 0; struct dirent* e; while ((e = readdir(d))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { char next[PATH_MAX]; if (snprintf(next, sizeof(next), "%s/%s", path, e->d_name) < (int)sizeof(next)) sum += tree_size(next, depth + 1); } closedir(d); return sum;
}
/* out: where the output goes, or -1 */
static int run_tool(char* const argv[], const char* dir, int out) { pid_t pid = fork(); if (!pid) { if (chdir(dir)) _exit(126); int null = open("/dev/null", O_RDWR); if (null < 0 || dup2(null, 0) < 0 || dup2(out >= 0 ? out : null, 1) < 0 || dup2(null, 2) < 0) _exit(126); execvp(argv[0], argv); _exit(127); } if (pid < 0) return -1; int status = child_status(pid); return status ? af_fail(status == 127 ? ENOTSUP : EBADMSG) : 0; }
static bool tar_name(const char* name) { static const char* const kinds[] = {".tar", ".tar.gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2", ".tar.zst"}; size_t n = strlen(name); for (unsigned i = 0; i < sizeof(kinds) / sizeof(*kinds); i++) { size_t k = strlen(kinds[i]); if (n > k && !strcasecmp(name + n - k, kinds[i])) return true; } return false; }
static int untar(const char* archive, const char* dir, const char* leaf) {
    char temp[PATH_MAX], dest[PATH_MAX]; if (af_join(temp, dir, ".nexus-extract-XXXXXX") || af_join(dest, dir, leaf) || !mkdtemp(temp)) return -1;
    char* argv[] = {"tar", "-xf", (char*)archive, "--no-same-owner", NULL}; int rc = run_tool(argv, temp, -1); if (!rc) rc = chmod(temp, 0755); if (!rc) rc = af_move(temp, dest); if (rc) { int e = errno; af_discard(AT_FDCWD, temp); errno = e; } return rc;
}
static int job_work(void) {
    struct record* r = job.shared; af_watch = &r->progress; if (job.kind == WORK_COPY) for (int i = 0; i < job.count; i++) r->progress.total += tree_size(job.sources[i], 0);
    for (int i = 0; i < job.count; i++) {
        const char* source = job.sources[i]; const char* leaf = strrchr(source, '/') + 1; char name[NAME_MAX + 1], dest[PATH_MAX]; snprintf(r->at, sizeof(r->at), "%.250s", leaf); if (r->progress.cancel) return af_fail(ECANCELED); int rc = 0;
        if (job.kind == WORK_DROP) { rc = trash_drop(source[0] == '/' ? leaf : source); if (rc) return -1; continue; }
        if (job.kind == WORK_EXTRACT) { char stem[NAME_MAX + 1]; snprintf(stem, sizeof(stem), "%s", leaf); char* dot = strrchr(stem, '.'); if (dot && dot != stem) *dot = 0; dot = strrchr(stem, '.'); if (dot && dot != stem && !strcasecmp(dot, ".tar")) *dot = 0; if (!free_name(job.folder, stem, name)) return -1; rc = tar_name(leaf) ? untar(source, job.folder, name) : af_extract(source, job.folder, name); }
        else if (job.kind == WORK_COMPRESS) {
            char wanted[NAME_MAX + 1], part[PATH_MAX]; const char* base = strrchr(job.folder, '/'); snprintf(wanted, sizeof(wanted), "%.240s.tar.gz", job.count == 1 ? leaf : base && base[1] ? base + 1 : "Archive"); if (!free_name(job.folder, wanted, name) || af_join(dest, job.folder, name) || af_join(part, job.folder, ".nexus-archive-XXXXXX")) return -1;
            int fd = mkostemp(part, O_CLOEXEC); if (fd < 0) return -1; mode_t mask = umask(0); umask(mask);   /* a new file, which tar gets as its output: a fixed name could be a link that came with an unpacked archive */
            char** argv = calloc((size_t)job.count + 5, sizeof(*argv)); int n = 0; if (!argv) { close(fd); unlink(part); return af_fail(ENOMEM); } argv[n++] = "tar"; argv[n++] = "-czf"; argv[n++] = "-"; argv[n++] = "--"; for (int k = 0; k < job.count; k++) argv[n++] = strrchr(job.sources[k], '/') + 1;
            rc = run_tool(argv, job.folder, fd); if (!rc && fchmod(fd, 0666 & ~mask) && errno != EPERM) rc = -1;   /* (EPERM: a drive whose files have no permissions of their own) */
            int e = errno; if (close(fd) && !rc) rc = -1; else errno = e;
            if (!rc) rc = af_move(part, dest); if (rc) { e = errno; unlink(part); errno = e; } i = job.count;
        } else {
            size_t n = strlen(source); if (!strncmp(job.folder, source, n) && (!job.folder[n] || job.folder[n] == '/')) return af_fail(ELOOP);
            char parent[PATH_MAX]; snprintf(parent, sizeof(parent), "%s", source); char* s = strrchr(parent, '/'); s[s == parent] = 0; if (job.kind == WORK_MOVE && !strcmp(parent, job.folder)) continue;     /* it is already there */
            if (!free_name(job.folder, leaf, name) || af_join(dest, job.folder, name)) return -1;
            if (job.kind == WORK_MOVE) { rc = af_move(source, dest); if (rc && errno == EXDEV) { r->progress.total += tree_size(source, 0); rc = af_copy(source, job.folder, name); if (!rc) { sync(); int dir = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (dir >= 0) { af_discard(dir, leaf); close(dir); } if (!access(source, F_OK)) return af_fail(EACCES); } } } else rc = af_copy(source, job.folder, name);
        }
        if (rc) return -1;
        size_t k = strlen(name) + 1; if (r->names + k <= sizeof(r->list)) { memcpy(r->list + r->names, name, k); r->names += k; }
    }
    return 0;
}
static void job_free(void) { for (int i = 0; i < job.count; i++) free(job.sources[i]); free(job.sources); if (job.shared) munmap(job.shared, sizeof(*job.shared)); memset(&job, 0, sizeof(job)); }
static void job_start(enum work kind, char** sources, int count, const char* target) {   /* takes the sources */
    if (job.kind) { say(true, "Wait until the current operation is finished."); for (int i = 0; i < count; i++) free(sources[i]); free(sources); return; }
    job.kind = kind; job.sources = sources; job.count = count; job.since = app_ms(); snprintf(job.folder, sizeof(job.folder), "%s", target); job.shared = mmap(NULL, sizeof(*job.shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (job.shared == MAP_FAILED) { job.shared = NULL; fail("Start"); job_free(); return; }
    fflush(NULL); job.pid = fork(); if (job.pid < 0) { fail("Start"); job_free(); return; }
    if (!job.pid) { aurora_child_disconnect(); signal(SIGCHLD, SIG_DFL); errno = 0; int rc = job_work(); job.shared->code = rc ? errno ? errno : EIO : 0; _exit(rc ? 1 : 0); }
    app_redraw();
}
static void undo_clear(void) { for (int i = 0; i < undo.count; i++) { free(undo.names[0][i]); free(undo.names[1][i]); } undo.count = undo.kind = 0; }
static void undo_add(int kind, const char* now, const char* before) { if (undo.kind != kind) undo_clear(); undo.kind = kind; if (undo.count < 256) { undo.names[0][undo.count] = strdup(now); undo.names[1][undo.count++] = strdup(before); } }
static void job_done(int status) {
    struct record* r = job.shared; int code = WIFEXITED(status) ? WEXITSTATUS(status) ? r->code ? r->code : EIO : 0 : EIO; enum work kind = job.kind; int count = job.count; char at[NAME_MAX + 1]; snprintf(at, sizeof(at), "%s", r->at);
    static const char* const did[] = {"", "Copied", "Moved", "Extracted", "Compressed", "Deleted"}; static const char* const doing[] = {"", "Copy", "Move", "Extract", "Compress", "Delete"}; bool here = !strcmp(job.folder, folder);
    if (kind == WORK_MOVE && !code) { undo_clear(); size_t p = 0; for (int i = 0; i < count && p < r->names; i++) { char parent[PATH_MAX]; snprintf(parent, sizeof(parent), "%s", job.sources[i]); char* s = strrchr(parent, '/'); s[s == parent] = 0; if (!strcmp(parent, job.folder)) continue; char dest[PATH_MAX]; if (!af_join(dest, job.folder, r->list + p)) undo_add(1, dest, job.sources[i]); p += strlen(r->list + p) + 1; } }
    if (!search.text[0]) read_folder(folder, true); if (here && !search.text[0] && r->names) { mark_none(); int first = -1; for (size_t p = 0; p < r->names; p += strlen(r->list + p) + 1) for (int i = 0; i < item_count; i++) if (!strcmp(items[i].name, r->list + p)) { items[i].marked = true; if (first < 0 || i < first) first = i; } if (first >= 0) { current = anchor = first; reveal(first); } }
    job_free(); space_read = 0; if (code) { errno = code; char what[320]; snprintf(what, sizeof(what), "%s \"%s\"", doing[kind], at); if (code == ELOOP) say(true, "A folder cannot be put into itself."); else if (code == ECANCELED) say(false, "%s cancelled.", doing[kind]); else fail(what); }
    else if (count == 1) say(false, "%s \"%s\".", did[kind], at); else say(false, "%s %d items.", did[kind], count);
}
static char** marked_paths(int* count) {
    int n = marked_count(); *count = 0; if (!n) return NULL; char** list = calloc((size_t)n, sizeof(*list)); if (!list) return NULL;
    for (int i = 0; i < item_count; i++) if (items[i].marked) { char full[PATH_MAX]; full_path(&items[i], full); if ((list[*count] = strdup(full))) (*count)++; } return list;
}

/* ---- commands ---- */
static void clip_set(bool cut) {
    int n; char** list = marked_paths(&n); if (!n) return; for (int i = 0; i < clip_count; i++) free(clip_files[i]); free(clip_files); clip_files = list; clip_count = n; clip_cut = cut; size_t size = 0; for (int i = 0; i < n; i++) size += strlen(list[i]) + 1; char* text = malloc(size + 1);
    if (text) { size_t at = 0; for (int i = 0; i < n; i++) at += (size_t)sprintf(text + at, "%s%s", i ? "\n" : "", list[i]); app_copy(text, at); free(text); }     /* other programs get the paths */
    say(false, n == 1 ? "%s 1 item. Open a folder and paste it there." : "%s %d items. Open a folder and paste them there.", cut ? "Cut" : "Copied", n);
}
static void paste_into(const char* target) { if (!clip_count) { say(false, "Nothing to paste: copy or cut something first."); return; } char** list = calloc((size_t)clip_count, sizeof(*list)); if (!list) return; for (int i = 0; i < clip_count; i++) list[i] = strdup(clip_files[i]); int n = clip_count; bool cut = clip_cut; if (cut) { for (int i = 0; i < clip_count; i++) free(clip_files[i]); free(clip_files); clip_files = NULL; clip_count = 0; } job_start(cut ? WORK_MOVE : WORK_COPY, list, n, target); }
static void drop_marked(bool yes) { if (!yes) return; int n; char** list = marked_paths(&n); if (n) job_start(WORK_DROP, list, n, folder); }
static void drop_all(bool yes) { if (!yes) return; for (int i = 0; i < item_count; i++) items[i].marked = true; drop_marked(true); }
static void to_trash(void) {
    int n = marked_count(), done = 0, kept = 0; if (!n) return; char last[NAME_MAX + 1] = ""; if (trash_shown) { char text[200]; snprintf(text, sizeof(text), n == 1 ? "This item is deleted for good and cannot be restored." : "These %d items are deleted for good and cannot be restored.", n); ui_ask("Delete permanently?", text, "Delete", UI_DANGER, drop_marked); return; }
    if (own_trash) { say(false, "Press Enter to put an item back into the folder."); return; } undo_clear();
    int next = current; for (int i = 0; i < item_count; i++) if (items[i].marked) {
        char full[PATH_MAX], stored[NAME_MAX + 1]; full_path(&items[i], full); int rc = trash_put(full, stored);
        if (!rc) undo_add(2, stored, full); else if (errno == EXDEV) { char dir[PATH_MAX]; snprintf(dir, sizeof(dir), "%s", full); char* s = strrchr(dir, '/'); char leaf[NAME_MAX + 1]; snprintf(leaf, sizeof(leaf), "%s", s + 1); s[s == dir] = 0; rc = af_trash(dir, leaf, false); if (!rc) kept++; }
        if (rc) { char what[320]; snprintf(what, sizeof(what), "Move \"%.200s\" to the Trash", items[i].leaf); fail(what); break; }
        snprintf(last, sizeof(last), "%s", items[i].leaf); if (!done || i < next) next = i; done++;
    }
    if (done) { char* notice = kept ? " It is in this folder's own Trash." : ""; if (done == 1) say(false, "Moved \"%.120s\" to the Trash.%s", last, notice); else say(false, "Moved %d items to the Trash.%s", done, kept ? " They are in this folder's own Trash." : ""); }
    if (search.text[0]) search_start(); else { read_folder(folder, false); if (next >= item_count) next = item_count - 1; if (next >= 0) { items[next].marked = true; current = anchor = next; } } space_read = 0;
}
static void restore_marked(void) {
    int done = 0; for (int i = 0; i < item_count; i++) if (items[i].marked) {
        char dest[PATH_MAX]; int rc; if (trash_shown) rc = trash_restore(items[i].name, dest); else { char parent[PATH_MAX]; snprintf(parent, sizeof(parent), "%s", folder); char* s = strrchr(parent, '/'); s[s == parent] = 0; rc = af_trash(parent, items[i].name, true); }
        if (rc) { char what[320]; snprintf(what, sizeof(what), "Put back \"%.200s\"", items[i].leaf); fail(what); break; } done++;
    }
    if (done) say(false, done == 1 ? "Put back %d item." : "Put back %d items.", done); read_folder(folder, false);
}
static void undo_last(void) {
    if (!undo.count) { say(false, "Nothing to undo."); return; } int n = 0; for (int i = 0; i < undo.count; i++) { char dest[PATH_MAX]; if (undo.kind == 2 ? trash_restore(undo.names[0][i], dest) : af_move(undo.names[0][i], undo.names[1][i])) { fail("Undo"); break; } n++; }
    if (n == undo.count) say(false, "Undone."); undo_clear(); reload();
}
static char renaming[NAME_MAX + 1];
static void renamed(const char* text) {
    if (!text || !strcmp(text, renaming)) return; if (!af_name(text) || !strcasecmp(text, AF_TRASH)) { say(true, "A name cannot be empty or contain a slash."); return; }
    char from[PATH_MAX], to[PATH_MAX]; const char* slash = strrchr(renaming, '/'); char name[PATH_MAX]; snprintf(name, sizeof(name), "%.*s%s", slash ? (int)(slash - renaming + 1) : 0, renaming, text); snprintf(from, sizeof(from), "%s%s%s", folder, folder[1] ? "/" : "", renaming); snprintf(to, sizeof(to), "%s%s%s", folder, folder[1] ? "/" : "", name);
    if (af_move(from, to)) { fail("Rename"); return; } undo_clear(); undo_add(1, to, from); reload(); choose_name(name); say(false, "Renamed to \"%s\".", text);
}
static void rename_current(void) { if (current < 0 || current >= item_count || trash_shown || own_trash) return; const struct item* i = &items[current]; snprintf(renaming, sizeof(renaming), "%s", i->name); const char* dot = i->folder ? NULL : strrchr(i->leaf, '.'); ui_ask_text(i->folder ? "Rename folder" : "Rename file", NULL, i->leaf, "Rename", dot && dot != i->leaf ? (int)(dot - i->leaf) : -1, renamed); }
static bool making_file;
static void made(const char* text) {
    if (!text) return; char full[PATH_MAX]; if (!af_name(text) || !strcasecmp(text, AF_TRASH)) { say(true, "A name cannot be empty or contain a slash."); return; } if (af_join(full, folder, text)) { fail("Create"); return; }
    if (making_file) { int fd = open(full, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644); if (fd < 0) { fail("Create file"); return; } close(fd); } else if (mkdir(full, 0755)) { fail("Create folder"); return; }
    read_folder(folder, false); choose_name(text); say(false, making_file ? "File created." : "Folder created.");
}
static void make_item(bool file) { if (trash_shown || own_trash) return; char name[NAME_MAX + 1]; making_file = file; if (!free_name(folder, file ? "New text file.txt" : "New folder", name)) return; ui_ask_text(file ? "New text file" : "New folder", NULL, name, "Create", file && strrchr(name, '.') ? (int)(strrchr(name, '.') - name) : -1, made); }
static void wine_open(const char* full) {
    if (access("/usr/bin/wine", X_OK)) { say(true, "Windows programs need Wine, which is not installed."); return; }
    bool steam = steam_program(full); int session = 0;   /* aurora_steam.h: Wine's X11 driver, its options, first program of the session */
    if (steam) { int allowed = steam_start_allowed(&session); if (allowed) { say(true, "%s", allowed == -EBUSY ? STEAM_BUSY_TEXT : STEAM_NO_X11_TEXT); return; } }
    pid_t pid = fork(); if (pid < 0) { fail("Start Windows program"); return; }
    if (!pid) {
        aurora_child_disconnect(); if (chdir(folder)) {} setsid();
        if (steam) { steam_child_setup(session); execl("/usr/bin/wine", "wine", full, STEAM_OPTION_1, STEAM_OPTION_2, (char*)NULL); perror("Start Steam"); _exit(127); }
        execl("/usr/bin/wine", "wine", "start", "/unix", full, (char*)NULL); perror("Start Windows program"); _exit(127);
    }
    printf("[64] AURORA FILES WINE pid=%ld path=%s\n", (long)pid, full); fflush(stdout); say(false, "Starting \"%.120s\" with Wine...", strrchr(full, '/') + 1);
}
/* .exe and .com also need the MZ header, so a text file named after a domain (example.com) stays a text file. */
static bool windows_program(const char* full) {
    static const char* const kinds[] = {".msi", ".lnk", ".bat", ".cmd", ".exe", ".com"}; size_t n = strlen(full); int kind = -1; for (int i = 0; i < 6; i++) if (n > 4 && !strcasecmp(full + n - 4, kinds[i])) kind = i; if (kind < 0) return false; if (kind < 4) return true;
    char magic[2]; int fd = open(full, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return false; bool program = read(fd, magic, 2) == 2 && magic[0] == 'M' && magic[1] == 'Z'; close(fd); return program;
}
static void started(bool ok, const char* what) { if (!ok) fail(what); }
static void extract_marked(void) { int n; char** list = marked_paths(&n); if (n) job_start(WORK_EXTRACT, list, n, folder); }
static void open_item(int index) {
    if (index < 0 || index >= item_count) return; struct item* i = &items[index]; char full[PATH_MAX]; full_path(i, full); struct stat st; if (stat(full, &st)) { fail("Open"); return; }
    if (S_ISDIR(st.st_mode)) { if (trash_shown) { say(false, "Put the folder back to open it."); return; } go(full, 0); return; }
    if (!S_ISREG(st.st_mode)) { say(true, "\"%.120s\" is a device or a pipe, not a file.", i->leaf); return; }
    if (trash_shown || own_trash) { restore_marked(); return; }
    if (windows_program(full)) { wine_open(full); return; }
    if (app_open_chosen(full)) return;
    if (i->kind == KIND_ANDROID) {   /* the Android disk's android-session installs them (it starts Android first when needed) */
        static char session[] = "/android/nexus/bin/android-session"; if (access(session, X_OK)) { say(true, "Android apps need the Android disk, which is not installed."); return; }
        char* argv[] = {session, "install", full, NULL}; if (app_start(NULL, argv)) { printf("[64] AURORA FILES APK path=%s\n", full); fflush(stdout); say(false, "Installing the Android app..."); } else fail("Install Android app"); return;
    }
    if (i->kind == KIND_PACKAGE) { char* argv[] = {"/bin/xdg-open", full, NULL}; started(app_start(NULL, argv), "Open installer"); return; }
    if (tar_name(i->leaf)) { extract_marked(); return; }
    if (i->kind == KIND_PDF || i->kind == KIND_AUDIO || i->kind == KIND_VIDEO || i->kind == KIND_WEB) { if (!app_open_document(full)) say(true, "Opening this file needs a web browser. Install one with Software Center."); return; }
    enum file_type kind = file_type_of(full, &st);
    if (kind == FILE_IMAGE || i->kind == KIND_IMAGE) { size_t n = strlen(full); if (n > 4 && !strcasecmp(full + n - 4, ".svg")) { if (!app_start_browser(full)) say(true, "SVG pictures need a web browser."); return; } started(app_start_aurora("photos", full), "Open Photos"); }
    else if (kind == FILE_ZIP || kind == FILE_RAR) { if (i->kind == KIND_OFFICE) say(true, "Office documents need an office program. Install one with Software Center."); else extract_marked(); }
    else if (kind == FILE_MACH) say(true, "This is a program for macOS. It cannot run here.");
    else if (kind == FILE_NATIVE || kind == FILE_APPIMAGE) { if (access(full, X_OK)) say(true, "This program has no permission to run. Allow it in the details panel."); else started(app_start_aurora("runfile", full), "Open Terminal"); }
    else if (kind == FILE_ELF) say(true, "This is a program or library for another kind of computer.");
    else if (kind == FILE_BINARY || kind == FILE_SPECIAL) say(true, "No program here can open \"%.120s\".", i->leaf);
    else started(app_start_aurora("notes", full), "Open Notes");
}
static void open_marked(void) { int n = marked_count(); if (n <= 1 || trash_shown || own_trash) { if (trash_shown || own_trash) restore_marked(); else open_item(current); return; } int done = 0; for (int i = 0; i < item_count && done < 12; i++) if (items[i].marked && !items[i].folder) { open_item(i); done++; } }
static void copy_path(void) { char full[PATH_MAX]; if (marked_count() && current >= 0 && current < item_count) full_path(&items[current], full); else snprintf(full, sizeof(full), "%s", folder); app_copy(full, strlen(full)); say(false, "The path is on the clipboard."); }
static void set_view(int v) { view = v; settings_save(); reveal(current); }
static void set_order(int by) { if (order_by == by) order_down = !order_down; else { order_by = by; order_down = false; } settings_save(); sort_items(); }

/* ---- menus ---- */
enum { M_OPEN = 1, M_NOTES, M_PAINT, M_BROWSER, M_CUT, M_COPY, M_PASTE, M_PASTE_IN, M_RENAME, M_EXTRACT, M_COMPRESS, M_PATH, M_TERMINAL, M_TRASH, M_INFO, M_FOLDER, M_FILE, M_ALL, M_HIDDEN, M_RELOAD, M_RESTORE, M_DROP, M_EMPTY, M_LOCATION, M_ORDER, M_DUPLICATE = M_ORDER + 8 };
static void menu_pick(int id) {
    char full[PATH_MAX]; if (current >= 0 && current < item_count) full_path(&items[current], full); else snprintf(full, sizeof(full), "%s", folder);
    switch (id) {
    case M_OPEN: open_marked(); break; case M_NOTES: started(app_start_aurora("notes", full), "Open Notes"); break; case M_PAINT: started(app_start_aurora("paint", full), "Open Paint"); break; case M_BROWSER: if (!app_start_browser(full)) say(true, "No web browser is installed."); break;
    case M_CUT: clip_set(true); break; case M_COPY: clip_set(false); break; case M_PASTE: paste_into(folder); break; case M_PASTE_IN: paste_into(full); break; case M_RENAME: rename_current(); break; case M_EXTRACT: extract_marked(); break;
    case M_COMPRESS: { int n; char** list = marked_paths(&n); if (n) job_start(WORK_COMPRESS, list, n, folder); break; } case M_DUPLICATE: { int n; char** list = marked_paths(&n); if (n) job_start(WORK_COPY, list, n, folder); break; }
    case M_PATH: copy_path(); break; case M_TERMINAL: started(app_start_aurora("terminal", current >= 0 && current < item_count && items[current].folder && items[current].marked ? full : folder), "Open Terminal"); break; case M_TRASH: to_trash(); break; case M_INFO: show_panel = !show_panel; settings_save(); break;
    case M_FOLDER: make_item(false); break; case M_FILE: make_item(true); break; case M_ALL: for (int i = 0; i < item_count; i++) items[i].marked = true; if (current < 0 && item_count) current = 0; break; case M_HIDDEN: show_hidden = !show_hidden; settings_save(); reload(); break;
    case M_RELOAD: reload(); break; case M_RESTORE: restore_marked(); break; case M_DROP: to_trash(); break; case M_LOCATION: location_focus = true; search_focus = false; ui_edit_set(&location, folder); ui_edit_all(&location); break;
    case M_EMPTY: ui_ask("Empty the Trash?", "Everything in it is deleted for good.", "Empty Trash", UI_DANGER, drop_all); break;
    default: if (id >= M_ORDER && id < M_ORDER + 4) set_order(id - M_ORDER); break;
    }
}
static void item_menu(int x, int y) {
    const struct item* i = &items[current]; struct ui_item m[20]; int n = 0, many = marked_count(); char full[PATH_MAX]; full_path(i, full);
    #define ADD(...) m[n++] = (struct ui_item){__VA_ARGS__}
    if (trash_shown || own_trash) { ADD(M_RESTORE, "Put back", G_RESTORE, 0, "Enter"); if (trash_shown) { ADD(0, NULL, 0, 0, NULL); ADD(M_DROP, "Delete permanently...", G_TRASH, UI_DANGER, "Del"); } ui_menu(x, y, m, n, menu_pick); return; }
    ADD(M_OPEN, "Open", G_OPEN, 0, "Enter"); if (many == 1 && !i->folder) { if (i->kind == KIND_IMAGE) ADD(M_PAINT, "Edit in Paint", G_BRUSH, 0, NULL); else if (i->kind == KIND_WEB || i->kind == KIND_CODE || i->kind == KIND_TEXT || i->kind == KIND_FILE) ADD(M_NOTES, "Open in Notes", G_NOTE, 0, NULL); }
    if (many == 1 && i->folder) ADD(M_TERMINAL, "Open in Terminal", G_TERMINAL, 0, NULL);
    ADD(0, NULL, 0, 0, NULL); ADD(M_CUT, "Cut", G_CUT, 0, "Ctrl+X"); ADD(M_COPY, "Copy", G_COPY, 0, "Ctrl+C"); if (many == 1 && i->folder && clip_count) ADD(M_PASTE_IN, "Paste into this folder", G_PASTE, 0, NULL); ADD(M_DUPLICATE, "Duplicate", G_LAYERS, 0, "Ctrl+D");
    ADD(0, NULL, 0, 0, NULL); if (many == 1) ADD(M_RENAME, "Rename...", G_PENCIL, 0, "F2"); if (i->kind == KIND_ARCHIVE) ADD(M_EXTRACT, "Extract here", G_ARCHIVE, 0, "Ctrl+E"); ADD(M_COMPRESS, "Compress", G_ARCHIVE, 0, NULL); ADD(M_PATH, "Copy path", G_LINK, 0, NULL);
    if (!show_panel) ADD(M_INFO, "Show details", G_INFO, 0, "Ctrl+I"); ADD(0, NULL, 0, 0, NULL); ADD(M_TRASH, "Move to Trash", G_TRASH, UI_DANGER, "Del"); ui_menu(x, y, m, n, menu_pick);
}
static void folder_menu(int x, int y, bool all) {
    struct ui_item m[20]; int n = 0; if (trash_shown) { ADD(M_EMPTY, "Empty Trash...", G_TRASH, item_count ? UI_DANGER : UI_OFF, NULL); ADD(M_RELOAD, "Refresh", G_REFRESH, 0, "F5"); ui_menu(x, y, m, n, menu_pick); return; }
    if (!all) { ADD(M_FOLDER, "New folder...", G_FOLDER_PLUS, 0, "Ctrl+Shift+N"); ADD(M_FILE, "New text file...", G_FILE, 0, NULL); ADD(M_PASTE, "Paste", G_PASTE, clip_count ? 0 : UI_OFF, "Ctrl+V"); ADD(0, NULL, 0, 0, NULL); }
    static const char* const by[] = {"Sort by name", "Sort by date", "Sort by size", "Sort by kind"}; for (int i = 0; i < 4; i++) ADD(M_ORDER + i, by[i], order_by == i ? order_down ? G_UP : G_DOWN : 0, order_by == i ? UI_ON : 0, NULL);
    ADD(0, NULL, 0, 0, NULL); ADD(M_HIDDEN, show_hidden ? "Hide hidden files" : "Show hidden files", show_hidden ? G_EYE_OFF : G_EYE, 0, "Ctrl+H"); ADD(M_INFO, show_panel ? "Hide details" : "Show details", G_INFO, 0, "Ctrl+I"); ADD(M_ALL, "Select all", G_CHECK, 0, "Ctrl+A"); ADD(M_RELOAD, "Refresh", G_REFRESH, 0, "F5");
    ADD(0, NULL, 0, 0, NULL); ADD(M_LOCATION, "Go to folder...", G_ARROW_RIGHT, 0, "Ctrl+L"); ADD(M_TERMINAL, "Open in Terminal", G_TERMINAL, 0, NULL); ui_menu(x, y, m, n, menu_pick);
}

/* ---- drawing ---- */
static struct { bool pressed, moved, on; int item, x, y, drop; bool single; } pull;       /* dragging items */
static struct { bool on; int x0, y0, x1, y1; } band;                                   /* rubber band, y in list coordinates */
static struct { char label[NAME_MAX + 1], path[PATH_MAX]; } crumbs[24]; static int crumb_count;
static void crumb(const char* label, const char* path) { if (crumb_count == 24) { memmove(crumbs + 1, crumbs + 2, sizeof(*crumbs) * 22); crumb_count--; } snprintf(crumbs[crumb_count].label, sizeof(crumbs->label), "%s", label); snprintf(crumbs[crumb_count++].path, sizeof(crumbs->path), "%s", path); }
static void crumbs_make(void) {
    crumb_count = 0; const char *home = file_home(), *rest = folder; char at[PATH_MAX]; if (trash_shown) { crumb("Trash", folder); return; } size_t n = strlen(home);
    if (!strncmp(folder, home, n) && (!folder[n] || folder[n] == '/')) { crumb("Home", home); rest = folder + n; snprintf(at, sizeof(at), "%s", home); } else {
        bool drive = false; for (int i = 0; i < places_count(); i++) { const struct place_drive* d = places_drive(i); size_t k = strlen(d->point); if (!strncmp(folder, d->point, k) && (!folder[k] || folder[k] == '/')) { crumb(d->name, d->point); rest = folder + k; snprintf(at, sizeof(at), "%s", d->point); drive = true; } }
        if (!drive) { crumb("Computer", "/"); at[0] = 0; } }
    while (*rest) { while (*rest == '/') rest++; if (!*rest) break; const char* end = strchrnul(rest, '/'); char part[NAME_MAX + 1]; snprintf(part, sizeof(part), "%.*s", (int)(end - rest), rest); size_t k = strlen(at); snprintf(at + k, sizeof(at) - k, "/%s", part); crumb(!strcmp(part, AF_TRASH) ? "Trash of this folder" : part, at); rest = end; }
}
static void draw_crumbs(int x, int right) {
    crumbs_make(); int total = 0, first = 0, widths[24]; for (int i = 0; i < crumb_count; i++) { widths[i] = ui_txt_w(crumbs[i].label, 14, i == crumb_count - 1) + 16; if (widths[i] > 220) widths[i] = 220; total += widths[i] + (i ? 14 : 0); }
    while (first < crumb_count - 1 && total + (first ? 30 : 0) > right - x) { total -= widths[first] + 14; first++; } if (first) { ui_icon_button(UI_ID(CRUMB, first - 1), x, 13, 26, G_MORE, 0, crumbs[first - 1].path); x += 28; ui_glyph(G_RIGHT, x - 3, 19, 14, UI_FAINT); x += 12; }
    for (int i = first; i < crumb_count; i++) {
        int id = UI_ID(CRUMB, i), w = widths[i]; if (x + w > right) w = right - x; if (w < 24) break; bool last = i == crumb_count - 1; if (!last || pull.on) ui_hot(id, x, 13, w, 26); if ((ui_over(id) && !last) || pull.drop == id) ui_tint(x, 13, w, 26, 7, 0xFFFFFF, 24);
        ui_txt_fit(x + 8, 26, w - 14, crumbs[i].label, 14, last, last ? UI_TEXT : UI_SUB); x += w; if (!last) { ui_glyph(G_RIGHT, x - 1, 19, 14, UI_FAINT); x += 14; }
    }
}
static const struct picture* thumb_of(const struct item* i, const char* full, int side) { return i->kind == KIND_IMAGE && i->size > 0 && i->size < (48 << 20) && !strcasestr(i->leaf, ".svg") && !strcasestr(i->leaf, ".heic") && !strcasestr(i->leaf, ".avif") ? picture_thumb(full, i->when, side) : NULL; }
static bool is_cut(const char* full) { if (clip_cut) for (int i = 0; i < clip_count; i++) if (!strcmp(clip_files[i], full)) return true; return false; }
static void draw_name(int cx, int y, int w, const char* name, bool on) {     /* one or two centred lines */
    int n = (int)strlen(name), fit = n; while (fit > 0 && ui_txt_wn(name, fit, 13, 0) > w) { do fit--; while (fit > 0 && ((unsigned char)name[fit] & 0xC0) == 0x80); }
    if (fit == n) { int tw = ui_txt_w(name, 13, 0); if (on) ui_box(cx - tw / 2 - 7, y - 10, tw + 14, 20, 6, app_focused() ? ui_accent : 0x4A4C54); ui_txt(cx - tw / 2, y, name, 13, 0, on ? 0xFFFFFF : UI_TEXT); return; }
    int cut = fit; for (int k = fit; k > fit / 2; k--) if (name[k] == ' ' || name[k] == '-' || name[k] == '_' || name[k] == '.') { cut = k + (name[k] == ' ' ? 0 : 1); break; } if (cut > fit) cut = fit; char line[NAME_MAX + 1]; snprintf(line, sizeof(line), "%.*s", cut, name); const char* rest = name + cut; while (*rest == ' ') rest++;
    if (on) ui_box(cx - w / 2 - 5, y - 10, w + 10, 37, 7, app_focused() ? ui_accent : 0x4A4C54); ui_txt_c(cx, y, line, 13, 0, on ? 0xFFFFFF : UI_TEXT);
    char tail[NAME_MAX + 8]; snprintf(tail, sizeof(tail), "%s", rest); if (ui_txt_w(tail, 13, 0) > w) { int m = (int)strlen(rest), keep = m > 7 ? 7 : m; while (keep < m && ((unsigned char)rest[m - keep] & 0xC0) == 0x80) keep++; int head = m - keep; do { do head--; while (head > 0 && ((unsigned char)rest[head] & 0xC0) == 0x80); snprintf(tail, sizeof(tail), "%.*s...%s", head > 0 ? head : 0, rest, rest + m - keep); } while (head > 0 && ui_txt_w(tail, 13, 0) > w); }
    ui_txt_c(cx, y + 17, tail, 13, 0, on ? 0xFFFFFF : UI_TEXT);
}
static void draw_items(int x, int y, int w, int h) {
    int head = view ? 0 : COLUMNS_H; area_x = x; area_y = y + head; area_w = w; area_h = h - head; per_row = view ? w / CELL_W : 1; if (per_row < 1) per_row = 1; int rows = (item_count + per_row - 1) / per_row; char full[PATH_MAX], text[160];
    int date_w = w > 520 ? 150 : 0, size_w = w > 380 ? 92 : 0, kind_w = w > 680 ? (trash_shown || search.text[0] ? 200 : 150) : 0, name_w = w - 16 - date_w - size_w - kind_w;
    if (!view) {
        static const char* const heads[] = {"Name", "Modified", "Size", "Kind"}; int lefts[4] = {x + 8, x + 8 + name_w, x + 8 + name_w + date_w, x + 8 + name_w + date_w + size_w}, widths[4] = {name_w, date_w, size_w, kind_w};
        for (int i = 0; i < 4; i++) if (widths[i]) { int id = UI_ID(COLUMN, i), tx = lefts[i] + (i ? 8 : 12); const char* label = trash_shown && i == 1 ? "Deleted" : i == 3 && trash_shown ? "Original place" : i == 3 && search.text[0] ? "Folder" : heads[i]; ui_hot(id, lefts[i], y, widths[i], COLUMNS_H); int end = ui_txt(tx, y + 16, label, 12, order_by == i, ui_over(id) ? UI_TEXT : order_by == i ? UI_TEXT : UI_SUB); if (order_by == i) ui_glyph(order_down ? G_UP : G_DOWN, end + 3, y + 10, 12, UI_SUB); if (i) ui_vhair(lefts[i], y + 8, 14); }
        ui_hair(x, y + COLUMNS_H - 1, w);
    }
    ui_scroll_range(&list_scroll, area_h, view ? rows * CELL_H + 16 : rows * ROW_H + 8); int top = (int)list_scroll.pos; ui_clip(area_x, area_y, area_w, area_h); ui_hot(UI_ID(BLANK, 0), area_x, area_y, area_w, area_h);
    int first = view ? (top - 8) / CELL_H * per_row : (top - 2) / ROW_H; if (first < 0) first = 0;
    for (int i = first; i < item_count; i++) {
        int ix, iy, iw, ih; item_rect(i, &ix, &iy, &iw, &ih); iy += area_y - top; if (iy >= area_y + area_h) break; struct item* t = &items[i]; int id = UI_ID(ITEM, i); full_path(t, full); bool faded = t->leaf[0] == '.' || is_cut(full);
        if (view) {
            int cx = ix + iw / 2, icon = 60, icx = cx - icon / 2, icy = iy + 12; ui_hot(id, ix + 4, iy + 4, iw - 8, ih - 6); if (t->marked) ui_tint(cx - 42, iy + 5, 84, 76, 10, 0xFFFFFF, 26); else if (ui_over(id)) ui_tint(ix + 6, iy + 4, iw - 12, ih - 8, 10, 0xFFFFFF, 12); if (pull.drop == id) ui_stroke_color(ix + 6, iy + 4, iw - 12, ih - 8, 10, ui_accent, 255);
            const struct picture* p = thumb_of(t, full, 256); if (p) { int bw = 78, bh = 62, pw = p->w, ph = p->h; double k = (double)bw / pw < (double)bh / ph ? (double)bw / pw : (double)bh / ph; if (k > 1) k = 1; pw = (int)(pw * k); ph = (int)(ph * k); if (pw < 4) pw = 4; if (ph < 4) ph = 4; int px = cx - pw / 2, py = iy + 12 + (bh - ph) / 2; ui_tint(px - 1, py, pw + 2, ph + 2, 4, 0, 70); picture_draw(p, 0, 0, p->w, p->h, px, py, pw, ph, 3); } else file_icon((enum file_kind)t->kind, t->leaf, icx, icy, icon);
            if (t->link) { ui_dot(icx + 8, icy + icon - 8, 8, 0xF4F5F8); ui_glyph(G_LINK, icx + 3, icy + icon - 13, 10, 0x33363D); } if (faded) ui_tint(ix + 6, iy + 6, iw - 12, 76, 0, UI_BG, 120); draw_name(cx, iy + 92, iw - 14, t->leaf, t->marked);
        } else {
            ui_row(id, ix, iy, iw, ih - 1, t->marked); if (pull.drop == id) ui_stroke_color(ix, iy, iw, ih - 1, 7, ui_accent, 255); int cy = iy + ih / 2; uint32_t main = t->marked && app_focused() ? 0xFFFFFF : faded ? UI_SUB : UI_TEXT, sub = t->marked && app_focused() ? 0xD8E6FF : UI_SUB;
            const struct picture* p = thumb_of(t, full, 256); if (p) { double k = 22.0 / (p->w > p->h ? p->w : p->h); int pw = (int)(p->w * k), ph = (int)(p->h * k); if (pw < 3) pw = 3; if (ph < 3) ph = 3; picture_draw(p, 0, 0, p->w, p->h, ix + 10 + (22 - pw) / 2, cy - ph / 2, pw, ph, 2); } else file_icon((enum file_kind)t->kind, t->leaf, ix + 11, cy - 10, 20);
            ui_txt_fit(ix + 42, cy, name_w - 52, t->leaf, 14, 0, main); int cx = ix + name_w + 8;
            if (date_w) { file_date_text(text, sizeof(text), t->when); ui_txt_fit(cx, cy, date_w - 14, text, 13, 0, sub); cx += date_w; } if (size_w) { if (t->folder) strcpy(text, "-"); else file_size_text(text, sizeof(text), t->size); ui_txt_fit(cx, cy, size_w - 12, text, 13, 0, sub); cx += size_w; }
            if (kind_w) { if (trash_shown) snprintf(text, sizeof(text), "%.150s", t->origin ? t->origin : "Unknown"); else if (search.text[0]) { const char* s = strrchr(t->name, '/'); snprintf(text, sizeof(text), "%.*s", s ? (int)(s - t->name > 150 ? 150 : s - t->name) : 1, s ? t->name : "."); } else snprintf(text, sizeof(text), "%s%s", file_kind_name((enum file_kind)t->kind, t->leaf), t->link ? " (link)" : ""); ui_txt_fit(cx, cy, kind_w - 14, text, 13, 0, sub); }
        }
    }
    if (band.on) { int bx = band.x0 < band.x1 ? band.x0 : band.x1, bw = abs(band.x1 - band.x0), by = (band.y0 < band.y1 ? band.y0 : band.y1) - top + area_y, bh = abs(band.y1 - band.y0); if (by < area_y) { bh -= area_y - by; by = area_y; } if (by + bh > area_y + area_h) bh = area_y + area_h - by; if (bw > 1 && bh > 1) { ui_tint(bx, by, bw, bh, 3, ui_accent, 50); ui_stroke_color(bx, by, bw, bh, 3, ui_accent, 200); } }
    ui_unclip(); ui_scrollbar(UI_ID(BAR, 0), x + w - 9, area_y, area_h, &list_scroll);
    if (!item_count && !walk.on) { if (search.text[0]) ui_empty(x + w / 2, y + h / 2, G_SEARCH, "Nothing found", scope == 2 ? "No text file here contains these words." : scope ? "No name in this folder or below it matches." : "Try \"With subfolders\" or \"Inside files\"."); else if (trash_shown) ui_empty(x + w / 2, y + h / 2, G_TRASH, "The Trash is empty", "Deleted files stay here until you empty it."); else ui_empty(x + w / 2, y + h / 2, G_FOLDER, "This folder is empty", "Drag files here or press Ctrl+Shift+N for a new folder."); }
}
static void panel_line(int x, int* y, int w, const char* label, const char* value) { ui_txt(x, *y, label, 12, 0, UI_FAINT); *y = ui_para(x, *y + 9, w, value, 13, 18, UI_TEXT, 3) + 16; }
static void draw_panel(int x, int y, int w, int h) {
    ui_fill(x, y, w, h, UI_SIDE); ui_vhair(x, y, h); int n = marked_count(), cx = x + w / 2; char text[PATH_MAX], full[PATH_MAX]; const struct item* t = NULL; struct item self = {0}; if (n == 1) for (int i = 0; i < item_count; i++) if (items[i].marked) t = &items[i];
    if (n > 1) { int64_t sum = 0; int folders = 0; for (int i = 0; i < item_count; i++) if (items[i].marked) { if (items[i].folder) folders++; else sum += items[i].size; } ui_glyph(G_LAYERS, cx - 24, y + 60, 48, UI_FAINT); snprintf(text, sizeof(text), "%d items selected", n); ui_txt_c(cx, y + 138, text, 15, 1, UI_TEXT); file_size_text(full, sizeof(full), sum); snprintf(text, sizeof(text), folders ? "%s and %d folder%s" : "%s", full, folders, folders == 1 ? "" : "s"); ui_txt_c(cx, y + 162, text, 13, 0, UI_SUB); return; }
    if (!t) { struct stat st; const char* leaf = strrchr(folder, '/'); if (stat(folder, &st)) return; self.leaf = trash_shown ? "Trash" : leaf && leaf[1] ? leaf + 1 : "Computer"; self.mode = st.st_mode; self.folder = true; self.when = st.st_mtime; self.kind = KIND_FOLDER; t = &self; snprintf(full, sizeof(full), "%s", folder); } else full_path(t, full);
    const struct picture* p = thumb_of(t, full, 512); if (!p) p = thumb_of(t, full, 256); int at = y + 24;
    if (p) { double k = (double)(w - 36) / p->w < 170.0 / p->h ? (double)(w - 36) / p->w : 170.0 / p->h; if (k > 1) k = 1; int pw = (int)(p->w * k), ph = (int)(p->h * k); if (pw < 4) pw = 4; if (ph < 4) ph = 4; picture_draw(p, 0, 0, p->w, p->h, cx - pw / 2, at + (170 - ph) / 2, pw, ph, 6); at += 170; } else { file_icon((enum file_kind)t->kind, t->leaf, cx - 48, at + 14, 96); at += 124; }
    ui_txt_fit_c(cx, at + 22, w - 28, t->leaf, 15, 1, UI_TEXT); ui_txt_fit_c(cx, at + 43, w - 28, file_kind_name((enum file_kind)t->kind, t->leaf), 13, 0, UI_SUB); at += 74; ui_hair(x + 16, at - 12, w - 32); int lx = x + 18, lw = w - 36; at += 8;
    if (!t->folder) { file_size_text(text, sizeof(text), t->size); panel_line(lx, &at, lw, "Size", text); } if (p && p->full_w) { snprintf(text, sizeof(text), "%d x %d pixels", p->full_w, p->full_h); panel_line(lx, &at, lw, "Dimensions", text); } if (t->folder && t == &self) { snprintf(text, sizeof(text), "%d items", item_count); panel_line(lx, &at, lw, "Contents", text); }
    file_date_text(text, sizeof(text), t->when); panel_line(lx, &at, lw, trash_shown && t != &self ? "Deleted" : "Modified", text); struct stat st; if (at < y + h - 60 && !lstat(full, &st)) { struct passwd* u = getpwuid(st.st_uid); static const char* const what[] = {"No access", "Run only", "Write only", "Write and run", "Read only", "Read and run", "Read and write", "Read, write and run"}; int r = access(full, R_OK) ? 0 : 4, wr = access(full, W_OK) ? 0 : 2, ex = access(full, X_OK) ? 0 : 1; if (t->folder) ex = 0; snprintf(text, sizeof(text), "%s", what[r | wr | ex]); panel_line(lx, &at, lw, "You can", text); if (at < y + h - 60) panel_line(lx, &at, lw, "Owner", u ? u->pw_name : "unknown"); }
    if (at < y + h - 50) { char* s = strrchr(full, '/'); if (t->origin) snprintf(text, sizeof(text), "%s", t->origin); else snprintf(text, sizeof(text), "%.*s", s == full ? 1 : (int)(s - full), full); panel_line(lx, &at, lw, t->origin ? "Original place" : "Place", text); }
    if (t != &self && !t->folder && !trash_shown && S_ISREG(t->mode) && !(t->mode & 0100) && t->kind == KIND_PROGRAM && at < y + h - 46) ui_button(UI_ID(PANEL_ACT, 0), lx, y + h - 46, lw, 32, "Allow it to run", G_CHECK, 0);
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h; char text[400]; side_w = w >= 620 ? SIDE_W : 0; panel_w = show_panel && w - side_w >= 620 ? PANEL_W : 0; bool searching = search.text[0] != 0;
    if (side_w) { ui_fill(0, 0, side_w, h, UI_SIDE); ui_vhair(side_w - 1, 0, h); file_side_draw(UI_ID(SIDE, 0), 0, UI_HEADER + 2, side_w, h - 6, folder, true, pull.drop); }
    /* header */
    int x = side_w ? side_w + 10 : UI_LIGHTS + 4, right = w - 10; ui_icon_button(UI_ID(BACK, 0), x, 11, 30, G_LEFT, visit_at ? 0 : UI_OFF, "Back"); ui_icon_button(UI_ID(BACK, 1), x + 31, 11, 30, G_RIGHT, visit_at + 1 < visit_count ? 0 : UI_OFF, "Forward"); x += 68;
    ui_icon_button(UI_ID(MORE, 0), right - 32, 10, 32, G_MORE, 0, "More"); right -= 38; static const int views[] = {G_LIST, G_GRID}; static const char* const tips[] = {"List (Ctrl+1)", "Icons (Ctrl+2)"}; right -= 72; ui_icon_segments(UI_ID(VIEW, 0), right, 11, 30, views, tips, 2, view); right -= 6;
    if (!trash_shown && !own_trash) { ui_icon_button(UI_ID(NEW, 0), right - 32, 10, 32, G_FOLDER_PLUS, 0, "New folder"); right -= 38; } int sw = w - side_w > 720 ? 210 : w - side_w > 540 ? 160 : search_focus || searching ? 160 : 34;
    if (sw == 34) ui_icon_button(UI_ID(SEARCH, 1), right - 32, 10, 32, G_SEARCH, 0, "Search"); else { ui_entry(UI_ID(SEARCH, 0), right - sw, 11, sw, 30, &search, search_focus, "Search", G_SEARCH, 0); if (searching) ui_icon_button(UI_ID(SEARCH_CLEAR, 0), right - 28, 14, 24, G_CLOSE, 0, "Clear"); } right -= sw + 10;
    if (location_focus) ui_entry(UI_ID(LOCATION, 0), x, 11, right - x, 30, &location, true, "Folder", G_FOLDER, 0); else draw_crumbs(x, right);
    ui_hair(side_w, UI_HEADER - 1, w - side_w); int y = UI_HEADER, ax = side_w, aw = w - side_w - panel_w, bottom = h - STATUS_H;
    if (searching || search_focus) { static const char* const scopes[] = {"This folder", "With subfolders", "Inside files"}; int sg = aw - 24 < 380 ? aw - 24 : 380; ui_segments(UI_ID(SCOPE, 0), ax + 12, y + 8, sg, 28, scopes, 3, scope); if (searching && aw > 560) { snprintf(text, sizeof(text), walk.on ? "Searching... %d found" : limited ? "The first %d matches" : item_count == 1 ? "%d match" : "%d matches", item_count); ui_txt_r(ax + aw - 16, y + 22, text, 13, 0, UI_SUB); } ui_hair(ax, y + SCOPE_H - 1, aw); y += SCOPE_H; }
    else if (trash_shown && item_count) { ui_txt_fit(ax + 16, y + 22, aw - 170, "Items stay here until you empty the Trash.", 13, 0, UI_SUB); ui_button(UI_ID(EMPTY, 0), ax + aw - 142, y + 7, 130, 30, "Empty Trash", G_TRASH, UI_DANGER); ui_hair(ax, y + SCOPE_H - 1, aw); y += SCOPE_H; }
    else if (own_trash) { ui_txt_fit(ax + 16, y + 22, aw - 30, "Deleted from this folder. Double-click an item to put it back.", 13, 0, UI_SUB); ui_hair(ax, y + SCOPE_H - 1, aw); y += SCOPE_H; }
    draw_items(ax, y, aw, bottom - y); if (panel_w) draw_panel(w - panel_w, UI_HEADER, panel_w, bottom - UI_HEADER);
    /* status */
    ui_hair(ax, bottom, w - ax); int cy = bottom + STATUS_H / 2 + 1, sx = ax + 14, sr = w - 14; uint64_t now = app_ms();
    if (job.kind && now - job.since > 250) {
        static const char* const doing[] = {"", "Copying", "Moving", "Extracting", "Compressing", "Deleting"}; struct record* r = job.shared; uint64_t total = r->progress.total, done = r->progress.done; ui_icon_button(UI_ID(CANCEL, 0), sr - 22, cy - 12, 24, G_CLOSE, 0, "Cancel"); sr -= 34;
        if (total) { ui_progress(sr - 160, cy - 3, 160, 6, (int)(done > total ? 1000 : done * 1000 / total), ui_accent); sr -= 172; char p[32], q[32]; file_size_text(p, sizeof(p), (int64_t)done); file_size_text(q, sizeof(q), (int64_t)total); snprintf(text, sizeof(text), "%s \"%.80s\"   %s of %s", doing[job.kind], r->at, p, q); } else snprintf(text, sizeof(text), "%s \"%.80s\"...", doing[job.kind], r->at);
        ui_txt_fit(sx, cy, sr - sx, text, 12, 0, UI_TEXT);
    } else {
        char bin[PATH_MAX]; if (!trash_shown && !own_trash && !searching && !af_join(bin, folder, AF_TRASH) && !access(bin, F_OK)) { ui_button(UI_ID(OWN_TRASH, 0), sr - 146, cy - 12, 146, 24, "Trash of this folder", G_TRASH, UI_GHOST); sr -= 156; }
        if (space_text[0] && w - ax > 460) { ui_txt_r(sr, cy, space_text, 12, 0, UI_FAINT); sr -= ui_txt_w(space_text, 12, 0) + 16; }
        if (message[0] && now < message_until) ui_txt_fit(sx, cy, sr - sx, message, 12, 0, message_bad ? 0xFF8A80 : UI_TEXT);
        else { int n = marked_count(); int64_t sum = 0; for (int i = 0; i < item_count; i++) if (items[i].marked && !items[i].folder) sum += items[i].size; char size[32]; file_size_text(size, sizeof(size), sum); if (n && sum) snprintf(text, sizeof(text), "%d of %d selected, %s", n, item_count, size); else if (n) snprintf(text, sizeof(text), "%d of %d selected", n, item_count); else snprintf(text, sizeof(text), item_count == 1 ? "%d item" : limited ? "%d items (more are not shown)" : "%d items", item_count); ui_txt_fit(sx, cy, sr - sx, text, 12, 0, UI_SUB); }
    }
    if (pull.on) { int n = marked_count(), px, py; app_pointer(&px, &py); if (pull.item < item_count) { const struct item* t = &items[pull.item]; snprintf(text, sizeof(text), n > 1 ? "%d items" : "%.0d%.40s", n > 1 ? n : 0, t->leaf); int tw = ui_txt_w(text, 13, 1) + 46; if (px + 14 + tw > w) px = w - tw - 14; ui_tint(px + 13, py + 10, tw + 2, 34, 9, 0, 90); ui_box(px + 14, py + 9, tw, 32, 8, pull.drop ? ui_accent : 0x3A3C43); file_icon((enum file_kind)t->kind, t->leaf, px + 21, py + 15, 20); ui_txt(px + 48, py + 25, text, 13, 1, 0xFFFFFF); } }
}

/* ---- input ---- */
static void focus_search(void) { search_focus = true; location_focus = false; ui_edit_all(&search); }
static void select_click(int i) {
    unsigned mods = app_mods(); if (mods & APP_SHIFT && anchor >= 0) { if (!(mods & APP_CTRL)) mark_none(); for (int k = i < anchor ? i : anchor; k <= (i > anchor ? i : anchor) && k < item_count; k++) items[k].marked = true; current = i; }
    else if (mods & APP_CTRL) { items[i].marked = !items[i].marked; current = anchor = i; } else if (items[i].marked) { current = anchor = i; pull.single = true; } else { mark_none(); items[i].marked = true; current = anchor = i; }
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit), kind = UI_KIND(hit); char text[320], path[PATH_MAX]; pull.pressed = pull.single = false;
    if (kind != SEARCH) { search_focus = search_focus && (kind == SCOPE || kind == SEARCH_CLEAR); } if (kind != LOCATION) location_focus = false;
    switch (kind) {
    case SIDE: if (i >= FILE_SIDE_EJECT) { char at[PATH_MAX]; const struct place_drive* d = places_drive(i - FILE_SIDE_EJECT); snprintf(at, sizeof(at), "%s", d ? d->point : "-"); size_t n = strlen(at); if (!strncmp(folder, at, n) && (!folder[n] || folder[n] == '/')) go(file_home(), 0); if (chdir("/")) {} snprintf(text, sizeof(text), "%s", d ? d->name : ""); if (places_eject(i - FILE_SIDE_EJECT)) say(false, "Ejecting \"%s\"...", text); } else if (file_side_path(i, path, sizeof(path))) { if (i == 12) trash_make(); go(path, 0); } break;
    case BACK: go(NULL, i ? 1 : -1); break; case CRUMB: if (i < crumb_count) { snprintf(path, sizeof(path), "%s", crumbs[i].path); go(path, 0); } break; case LOCATION: ui_edit_click(&location, hit, x); break;
    case SEARCH: if (i) focus_search(); else { search_focus = true; location_focus = false; ui_edit_click(&search, hit, x); } break; case SEARCH_CLEAR: search_end(); break; case VIEW: set_view(i); break; case NEW: make_item(false); break; case MORE: folder_menu(win_w - 40, UI_HEADER - 6, false); break;
    case COLUMN: set_order(i); break; case SCOPE: scope = i; if (search.text[0]) search_start(); search_focus = true; break; case CANCEL: if (job.shared) { job.shared->progress.cancel = 1; if (job.kind == WORK_COMPRESS || job.kind == WORK_EXTRACT) say(false, "This step is finished first."); } break;
    case EMPTY: menu_pick(M_EMPTY); break; case OWN_TRASH: if (!af_join(path, folder, AF_TRASH)) go(path, 0); break; case PANEL_ACT: if (current >= 0 && current < item_count) { full_path(&items[current], path); if (chmod(path, (items[current].mode & 0777) | 0100)) fail("Allow"); else { say(false, "The program may run now."); reload(); } } break;
    case ITEM: if (i >= item_count) break; if (app_clicks() == 2 && !(app_mods() & (APP_CTRL | APP_SHIFT))) { choose(i, false); open_item(i); break; } select_click(i); pull.pressed = true; pull.item = i; pull.x = x; pull.y = y; break;
    case BLANK: if (!(app_mods() & (APP_CTRL | APP_SHIFT))) mark_none(); break;
    }
}
static int drop_target(int x, int y, char* path) {   /* the folder under the pointer that can take the dragged items */
    int hit = ui_at(x, y), i = UI_INDEX(hit); if (UI_KIND(hit) == ITEM && i < item_count && items[i].folder && !items[i].marked) { full_path(&items[i], path); return hit; }
    if (UI_KIND(hit) == SIDE && i < FILE_SIDE_EJECT && file_side_path(i, path, PATH_MAX)) return hit; if (UI_KIND(hit) == CRUMB && i < crumb_count && strcmp(crumbs[i].path, folder)) { snprintf(path, PATH_MAX, "%s", crumbs[i].path); return hit; } return 0;
}
static void drag(int x, int y, int phase) {
    char path[PATH_MAX]; static bool bar;
    if (phase == 0) { int kind = UI_KIND(ui_at(x, y)); bar = kind == BAR; if (bar) ui_scroll_drag(&list_scroll, y, area_y, area_h, 0); band.on = false; if (kind == BLANK) { band.x0 = band.x1 = x; band.y0 = band.y1 = y - area_y + (int)list_scroll.pos; band.on = true; } return; }
    if (phase == 1) {
        if (bar) { ui_scroll_drag(&list_scroll, y, area_y, area_h, 1); return; }
        if (pull.pressed && !pull.on && !trash_shown && !own_trash && abs(x - pull.x) + abs(y - pull.y) > 6) { pull.on = true; pull.single = false; if (pull.item < item_count) items[pull.item].marked = true; }
        if (pull.on) { pull.drop = drop_target(x, y, path); if (y < area_y + 24) ui_scroll_by(&list_scroll, -14); else if (y > area_y + area_h - 24) ui_scroll_by(&list_scroll, 14); app_redraw(); return; }
        if (band.on) { band.x1 = x < area_x ? area_x : x > area_x + area_w ? area_x + area_w : x; band.y1 = y - area_y + (int)list_scroll.pos; if (y < area_y) ui_scroll_by(&list_scroll, -20); else if (y > area_y + area_h) ui_scroll_by(&list_scroll, 20);
            int l = band.x0 < band.x1 ? band.x0 : band.x1, r = band.x0 + band.x1 - l, t = band.y0 < band.y1 ? band.y0 : band.y1, b = band.y0 + band.y1 - t; for (int i = 0; i < item_count; i++) { int ix, iy, iw, ih; item_rect(i, &ix, &iy, &iw, &ih); if (view) { ix += iw / 2 - 40; iw = 80; } items[i].marked = ix < r && ix + iw > l && iy < b && iy + ih > t; if (items[i].marked) current = anchor = i; } app_redraw(); }
        return;
    }
    if (pull.on) { int to = drop_target(x, y, path); if (to) { int n; if (UI_KIND(to) == SIDE && UI_INDEX(to) == 12) to_trash(); else { char** list = marked_paths(&n); if (n) job_start(app_mods() & APP_CTRL ? WORK_COPY : WORK_MOVE, list, n, path); } } }
    else if (pull.single && pull.item < item_count) { mark_none(); items[pull.item].marked = true; }
    pull.on = pull.pressed = pull.single = false; pull.drop = 0; band.on = false; bar = false; app_redraw();
}
static void context(int x, int y) {
    int hit = ui_at(x, y), i = UI_INDEX(hit), kind = UI_KIND(hit); search_focus = location_focus = false;
    if (kind == ITEM && i < item_count) { if (!items[i].marked) { mark_none(); items[i].marked = true; } current = anchor = i; item_menu(x, y); }
    else if (kind == BLANK) { mark_none(); current = -1; folder_menu(x, y, false); } else if (kind == COLUMN) folder_menu(x, y, true); else if (kind == CRUMB || y < UI_HEADER) { mark_none(); static const struct ui_item m[] = {{M_LOCATION, "Edit location...", G_PENCIL, 0, "Ctrl+L"}, {M_PATH, "Copy path", G_LINK, 0, NULL}, {M_TERMINAL, "Open in Terminal", G_TERMINAL, 0, NULL}}; ui_menu(x, y, m, 3, menu_pick); }
}
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&list_scroll, dy); }
static void move_to(int i, unsigned mods) { if (!item_count) return; if (i < 0) i = 0; if (i >= item_count) i = item_count - 1; if (mods & APP_SHIFT) { if (anchor < 0) anchor = current < 0 ? i : current; mark_none(); for (int k = i < anchor ? i : anchor; k <= (i > anchor ? i : anchor); k++) items[k].marked = true; current = i; reveal(i); } else choose(i, false); }
static void complete(void) {   /* Tab in the location field: the common beginning of the matching folders */
    char dir[PATH_MAX], *text = location.text; const char* slash = strrchr(text, '/'); const char* part = slash ? slash + 1 : text; size_t n = strlen(part), stem = (size_t)(part - text); if (!slash) snprintf(dir, sizeof(dir), "%s", folder); else snprintf(dir, sizeof(dir), "%s%.*s", text[0] == '~' ? file_home() : "", (int)(stem - (text[0] == '~')), text + (text[0] == '~'));
    DIR* d = opendir(dir[0] ? dir : "/"); if (!d) return; char best[NAME_MAX + 1] = ""; int found = 0; struct dirent* e; while ((e = readdir(d))) { if (e->d_name[0] == '.' && part[0] != '.') continue; if (strncasecmp(e->d_name, part, n) || !strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; struct stat st; if (fstatat(dirfd(d), e->d_name, &st, 0) || !S_ISDIR(st.st_mode)) continue; if (!found++) snprintf(best, sizeof(best), "%s", e->d_name); else { size_t k = 0; while (best[k] && tolower((unsigned char)best[k]) == tolower((unsigned char)e->d_name[k])) k++; best[k] = 0; } }
    closedir(d); if (!found) return; char next[1024]; snprintf(next, sizeof(next), "%.*s%s%s", (int)stem, text, best, found == 1 ? "/" : ""); ui_edit_set(&location, next);
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (location_focus) { if (sym == XKB_KEY_Escape) location_focus = false; else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { char to[1024]; snprintf(to, sizeof(to), "%s", location.text); if (go(to, 0)) location_focus = false; } else if (sym == XKB_KEY_Tab) complete(); else ui_edit_key(&location, sym, mods, utf8); return true; }
    if (search_focus) {
        if (sym == XKB_KEY_Escape) { search_end(); return true; } if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_Down) { search_focus = false; if (item_count) choose(0, false); return true; }
        char before[sizeof(search.text)]; strcpy(before, search.text); if (ui_edit_key(&search, sym, mods, utf8)) { if (strcmp(before, search.text)) search_start(); return true; } }
    bool ctrl = mods & APP_CTRL, alt = mods & APP_ALT, shift = mods & APP_SHIFT; uint32_t low = sym >= XKB_KEY_A && sym <= XKB_KEY_Z ? sym + 32 : sym; int page = view ? (area_h / CELL_H > 0 ? area_h / CELL_H : 1) * per_row : area_h / ROW_H;
    if (alt && (sym == XKB_KEY_Left || sym == XKB_KEY_Right)) { go(NULL, sym == XKB_KEY_Left ? -1 : 1); return true; } if (alt && sym == XKB_KEY_Up) { go_up(); return true; } if (alt && sym == XKB_KEY_Down) { open_marked(); return true; } if (alt && sym == XKB_KEY_Home) { go(file_home(), 0); return true; }
    if (ctrl) switch (low) {
        case XKB_KEY_a: menu_pick(M_ALL); return true; case XKB_KEY_c: clip_set(false); return true; case XKB_KEY_x: clip_set(true); return true; case XKB_KEY_v: paste_into(folder); return true; case XKB_KEY_z: undo_last(); return true; case XKB_KEY_d: menu_pick(M_DUPLICATE); return true; case XKB_KEY_e: extract_marked(); return true; case XKB_KEY_n: make_item(false); return true;
        case XKB_KEY_l: menu_pick(M_LOCATION); return true; case XKB_KEY_f: focus_search(); return true; case XKB_KEY_g: scope = 2; focus_search(); return true; case XKB_KEY_h: menu_pick(M_HIDDEN); return true; case XKB_KEY_i: menu_pick(M_INFO); return true; case XKB_KEY_r: reload(); return true; case XKB_KEY_1: set_view(0); return true; case XKB_KEY_2: set_view(1); return true;
        case XKB_KEY_b: { char bin[PATH_MAX]; trash_make(); trash_folder(bin, sizeof(bin), "files"); go(bin, 0); return true; } }
    switch (sym) {
    case XKB_KEY_Up: move_to(current < 0 ? 0 : current - per_row < 0 ? current : current - per_row, mods); return true; case XKB_KEY_Down: move_to(current < 0 ? 0 : current + per_row >= item_count && current / per_row == (item_count - 1) / per_row ? current : current + per_row, mods); return true;
    case XKB_KEY_Left: if (view) move_to(current - 1, mods); return true; case XKB_KEY_Right: if (view) move_to(current + 1, mods); return true; case XKB_KEY_Home: move_to(0, mods); return true; case XKB_KEY_End: move_to(item_count - 1, mods); return true; case XKB_KEY_Page_Up: move_to(current - page, mods); return true; case XKB_KEY_Page_Down: move_to(current + page, mods); return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: open_marked(); return true; case XKB_KEY_BackSpace: go_up(); return true; case XKB_KEY_F2: rename_current(); return true; case XKB_KEY_F5: reload(); return true; case XKB_KEY_space: menu_pick(M_INFO); return true;
    case XKB_KEY_Delete: case XKB_KEY_KP_Delete: to_trash(); return true; case XKB_KEY_Escape: if (search.text[0]) search_end(); else { mark_none(); message[0] = 0; } return true; }
    (void)shift; if (!ctrl && !alt && (unsigned char)utf8[0] > 32 && utf8[0] != 127) {     /* typing selects the item that begins so */
        static char typed[64]; static uint64_t when; if (app_ms() - when > 900) typed[0] = 0; when = app_ms(); if (!typed[0] && (utf8[0] == '/' || utf8[0] == '~')) { location_focus = true; ui_edit_set(&location, utf8); return true; }
        if (strlen(typed) + strlen(utf8) < sizeof(typed)) strcat(typed, utf8); for (int k = 0; k < item_count; k++) if (!strncasecmp(items[k].leaf, typed, strlen(typed))) { choose(k, false); break; } return true; }
    return false;
}
static bool tick(void) {
    bool changed = places_tick(); uint64_t now = app_ms(); static bool spoke; int status; pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) if (pid == job.pid) { job_done(status); changed = true; }
    char ejected[200]; bool failed; if (places_ejected(ejected, sizeof(ejected), &failed)) { say(failed, "%s", ejected); changed = true; }
    if (job.kind) changed = true; if (walk.on && walk_step(14)) changed = true; if (thumbs_ready()) changed = true; bool speaks = message[0] && now < message_until; if (spoke && !speaks) changed = true; spoke = speaks;
    if (!space_read || now - space_read > 4000) { struct statvfs v; char old[sizeof(space_text)]; strcpy(old, space_text); space_text[0] = 0; if (!statvfs(folder, &v) && v.f_blocks) { char t[32]; file_size_text(t, sizeof(t), (int64_t)v.f_bavail * (int64_t)v.f_frsize); snprintf(space_text, sizeof(space_text), "%s free", t); } space_read = now; if (strcmp(old, space_text)) changed = true; }
    if (now - polled > 800 && !walk.on && !search.text[0] && !job.kind && !pull.on && !band.on && !ui_overlay_open()) {     /* what other programs change here */
        polled = now; struct stat st; if (stat(folder, &st)) { if (errno == ENOENT) go(file_home(), 0); changed = true; }
        else if (st.st_mtim.tv_sec != folder_time.tv_sec || st.st_mtim.tv_nsec != folder_time.tv_nsec) { read_folder(folder, true); changed = true; }
        else if (area_h) { int first = view ? (int)list_scroll.pos / CELL_H * per_row : (int)list_scroll.pos / ROW_H, last = first + (view ? (area_h / CELL_H + 2) * per_row : area_h / ROW_H + 2); for (int i = first < 0 ? 0 : first; i <= last && i < item_count && !trash_shown; i++) { char full[PATH_MAX]; full_path(&items[i], full); if (!stat(full, &st) && !S_ISDIR(st.st_mode) && (st.st_size != items[i].size || st.st_mtime != items[i].when)) { items[i].size = st.st_size; items[i].when = st.st_mtime; changed = true; } } }
    }
    return changed;
}
static void leave(bool yes) { if (yes) { if (job.shared) job.shared->progress.cancel = 1; app_quit(); } }
static bool closing(void) { if (!job.kind) return true; ui_ask("Stop the operation?", "Files is still working. What is not finished yet is left as it was.", "Stop and close", UI_DANGER, leave); return false; }
static void cleanup(void) { walk_stop(); free(walk.stack); items_free(items, item_count); items = NULL; item_count = 0; undo_clear(); }
int files_app_open(const char* path) {
    static const struct app_hooks hooks = {.key = key, .context = context, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 40, .close = closing, .cleanup = cleanup}; settings_load(); file_user_folders(); trash_make(); const char* start = path && *path ? path : file_home(); char resolved[PATH_MAX];
    int id = window_create("Files", 0, 0, 100, 38, draw, NULL); if (id < 0) return id; app_size(1000, 640, 420, 340); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); snprintf(folder, sizeof(folder), "%s", file_home()); visits[0].folder = strdup(folder); visit_count = 1;
    if (!realpath(start, resolved) || !go(resolved, 0)) { if (path) fail("Open folder"); if (!read_folder(folder, false)) fail("Open folder"); } else if (visit_at) { free(visits[0].folder); free(visits[0].leaf); visits[0] = visits[1]; memset(&visits[1], 0, sizeof(visits[1])); visit_at = 0; visit_count = 1; }
    return id;
}
