/* Aurora Files: the real application on a window host in memory (aurora_app_host.h), with real folders under /tmp.
 * Runs as /sbin/init of a disposable image (tests/test_aurora_files_history.py). */
#define HOST_RECORDS_STARTS
#include "aurora_app_host.h"
#include "../arch/x86_64/aurora_files.c"
#include "../arch/x86_64/nexus_diskd.h"
bool diskd_request(const char* request, const char* key, char* reply, size_t size, bool interactive, const char* app) {   /* no disk service here */
    (void)request; (void)key; (void)interactive; (void)app; snprintf(reply, size, "ERROR no service"); return false;
}

static int named(const char* name) { for (int i = 0; i < item_count; i++) if (!strcmp(items[i].name, name)) return i; return -1; }
static bool exists(const char* path) { struct stat st; return !lstat(path, &st); }
static void put(const char* path, const char* text) { int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600); assert(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !close(fd)); }
static void wanted(const char* path) { h_key(XKB_KEY_l, APP_CTRL); assert(location_focus); h_key(XKB_KEY_a, APP_CTRL); h_type(path); h_type("\n"); }
static void find_text(int where, const char* text) { h_key(where ? XKB_KEY_g : XKB_KEY_f, APP_CTRL); if (where) h_press(UI_ID(SCOPE, where)); h_key(XKB_KEY_a, APP_CTRL); h_type(text); h_settle(!walk.on); }
#define ITEM_OF(name) UI_ID(ITEM, named(name))

static void navigation(const char* home) {
    char at[PATH_MAX];
    assert(item_count == 3 && !strcmp(items[0].name, "B side") && !strcmp(items[1].name, "zebra") && !strcmp(items[2].name, "alpha"));
    h_press_twice(ITEM_OF("zebra")); assert(!item_count && visit_at == 1);
    h_press(UI_ID(BACK, 0)); assert(!strcmp(folder, home) && visit_at == 0 && current == 1);       /* the folder we came from is chosen */
    h_press(UI_ID(BACK, 1)); assert(!item_count && visit_at == 1);
    h_key(XKB_KEY_BackSpace, 0); assert(!strcmp(folder, home) && current == 1);
    h_key(XKB_KEY_Left, APP_ALT); assert(!item_count); h_key(XKB_KEY_Right, APP_ALT); assert(item_count == 3);
    wanted("~/here/B side"); snprintf(at, sizeof(at), "%s/B side", home); assert(!location_focus && !strcmp(folder, at) && !item_count);
    wanted("/no/such/folder"); assert(!strcmp(folder, at) && message_bad); h_key(XKB_KEY_Escape, 0); h_key(XKB_KEY_Escape, 0);
    wanted(home); assert(item_count == 3);
    for (int i = 0; i < HISTORY; i++) { wanted("~/here/B side"); wanted(home); }
    assert(visit_count == HISTORY && visit_at == HISTORY - 1);
}
static void searching(void) {
    char block[8192]; memset(block, 'x', sizeof(block));
    find_text(0, "ALP"); assert(item_count == 1 && named("alpha") == 0); h_key(XKB_KEY_Escape, 0); assert(item_count == 3 && !search.text[0]);
    find_text(2, "hello"); assert(item_count == 1 && named("alpha") == 0); h_press(SEARCH_CLEAR << 16); assert(item_count == 3);
    int fd = open("alpha", O_WRONLY | O_APPEND); assert(fd >= 0); for (int i = 0; i < 32; i++) assert(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block)); assert(!close(fd));
    fd = open("alpha", O_WRONLY | O_APPEND); assert(fd >= 0 && write(fd, "outside", 7) == 7 && !close(fd));
    find_text(2, "outside"); assert(!item_count);                    /* beyond the part of a file that is searched */
    h_key(XKB_KEY_Escape, 0); fd = open("alpha", O_WRONLY | O_TRUNC); assert(fd >= 0 && write(fd, "hello", 5) == 5 && !close(fd)); h_key(XKB_KEY_F5, 0); h_key(XKB_KEY_Escape, 0); assert(item_count == 3);
}
static void changes(const char* home) {
    char at[PATH_MAX], bin[PATH_MAX];
    h_press(ITEM_OF("alpha")); assert(marked_count() == 1); h_key(XKB_KEY_c, APP_CTRL); assert(clip_count == 1 && !clip_cut && host.clipboard && strstr(host.clipboard, "alpha"));
    h_key(XKB_KEY_v, APP_CTRL); h_settle(!job.kind); assert(named("alpha (2)") >= 0 && item_count == 4);        /* a copy beside the original gets a free name */
    h_press(ITEM_OF("alpha (2)")); h_key(XKB_KEY_F2, 0); assert(ui_asking()); h_key(XKB_KEY_a, APP_CTRL); h_type("beta\n"); assert(!ui_asking() && exists("beta") && !exists("alpha (2)") && current == named("beta"));
    h_key(XKB_KEY_F2, 0); h_key(XKB_KEY_a, APP_CTRL); h_type("alpha\n"); assert(exists("beta") && exists("alpha") && message_bad);     /* never over another item */
    h_key(XKB_KEY_Escape, 0); h_key(XKB_KEY_z, APP_CTRL); h_settle(exists("alpha (2)")); assert(!exists("beta"));
    h_press(ITEM_OF("alpha (2)")); h_key(XKB_KEY_x, APP_CTRL); assert(clip_cut); wanted("~/here/B side"); h_key(XKB_KEY_v, APP_CTRL); h_settle(!job.kind); assert(named("alpha (2)") == 0 && !exists("alpha (2)")); wanted(home);
    int x, y, to_x, to_y; h_frame(); assert(h_find(ITEM_OF("alpha"), &x, &y) && h_find(ITEM_OF("zebra"), &to_x, &to_y)); h_drag_to(x, y, to_x, to_y); h_settle(!job.kind); assert(!exists("alpha") && exists("zebra/alpha"));       /* dropped on a folder: moved */
    h_key(XKB_KEY_z, APP_CTRL); h_settle(exists("alpha")); assert(!exists("zebra/alpha"));
    h_press(ITEM_OF("alpha")); h_key(XKB_KEY_Delete, 0); h_settle(!exists("alpha")); trash_folder(bin, sizeof(bin), "files"); assert(snprintf(at, sizeof(at), "%s/alpha", bin) > 0 && exists(at));
    h_key(XKB_KEY_b, APP_CTRL); assert(trash_shown && item_count == 1 && !strcmp(items[0].origin, home)); h_press(UI_ID(ITEM, 0)); h_key(XKB_KEY_Return, 0); h_settle(exists("alpha")); assert(!item_count);
    wanted(home); h_press(ITEM_OF("alpha")); h_key(XKB_KEY_Delete, 0); h_settle(!exists("alpha")); h_key(XKB_KEY_b, APP_CTRL); h_frame(); h_press(EMPTY << 16); assert(ui_asking()); h_type("\n"); h_settle(!item_count && !job.kind); assert(!exists(at)); wanted(home);
}
static void opening(const char* home) {
    char expected[PATH_MAX + 64]; const char* const package[] = {"HELLO.DEB", "hello_mixed.DeB", "hello_long.deb"};
    for (int i = 0; i < 3; i++) {
        put(package[i], "!<arch>\n"); h_key(XKB_KEY_F5, 0); h_press_twice(ITEM_OF(package[i])); assert(snprintf(expected, sizeof(expected), "|/bin/xdg-open|%s/%s", home, package[i]) > 0 && !strcmp(h_started, expected)); assert(!unlink(package[i]));
    }
    put("words.txt", "hello\n"); h_key(XKB_KEY_F5, 0); h_press_twice(ITEM_OF("words.txt")); assert(snprintf(expected, sizeof(expected), "|aurora|notes|%s/words.txt", home) > 0 && !strcmp(h_started, expected)); assert(!unlink("words.txt"));
    int before = h_starts; if (mkfifo("pipe", 0600)) { assert(errno == EPERM || errno == EOPNOTSUPP); return; }        /* FAT32 has no pipes */
    h_key(XKB_KEY_F5, 0); h_press_twice(ITEM_OF("pipe")); assert(h_starts == before && message_bad); assert(!unlink("pipe")); h_key(XKB_KEY_F5, 0);
}
static bool holds(const char* path, const char* text) { char got[64] = ""; int fd = open(path, O_RDONLY); assert(fd >= 0); ssize_t n = read(fd, got, sizeof(got) - 1); close(fd); return n >= 0 && !strcmp(got, text); }
/* An archive is written to a new file: a link that came with an unpacked folder, under the name that the unfinished archive
 * once had, does not lead tar (this program stands in for it, main) into another file of the user. */
static void compressing(void) {
    if (symlink("/sbin/init", "../tar")) { assert(errno == EPERM || errno == EOPNOTSUPP); return; }
    put("kept", "the user's own"); put("letter", "hello"); assert(!symlink("kept", ".nexus-archive.part") && !setenv("PATH", getenv("HOME"), 1));
    h_key(XKB_KEY_F5, 0); h_press(ITEM_OF("letter")); int n; char** list = marked_paths(&n); assert(n == 1); job_start(WORK_COMPRESS, list, n, folder); h_settle(!job.kind);
    assert(!message_bad && named("letter.tar.gz") >= 0 && holds("letter.tar.gz", "archive of letter\n") && holds("kept", "the user's own"));
    struct stat own, st; assert(!lstat(".nexus-archive.part", &st) && S_ISLNK(st.st_mode) && !lstat("kept", &own) && !lstat("letter.tar.gz", &st) && S_ISREG(st.st_mode));
    assert((own.st_mode & 0777) != 0600 || (st.st_mode & 0777) == 0644);        /* a FAT32 root does not keep the permissions that put() gives */
    DIR* d = opendir("."); assert(d); for (struct dirent* e; (e = readdir(d));) assert(strncmp(e->d_name, ".nexus-archive-", 15)); closedir(d);        /* nothing unfinished is left */
    assert(!unlink("kept") && !unlink("letter") && !unlink(".nexus-archive.part") && !unlink("letter.tar.gz") && !unlink("../tar")); h_key(XKB_KEY_F5, 0);
}
int main(int argc, char** argv) {
    if (argc == 5 && !strcmp(argv[0], "tar")) {        /* tar -czf ARCHIVE -- NAME, for compressing() */
        int fd = strcmp(argv[2], "-") ? open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0600) : 1; return dprintf(fd, "archive of %s\n", argv[4]) < 0;
    }
    umask(022); char user[] = "/tmp/files-XXXXXX", home[64]; assert(mkdtemp(user) && !setenv("HOME", user, 1) && !unsetenv("XDG_DATA_HOME") && !chdir(user) && !mkdir("here", 0700) && !chdir("here"));
    snprintf(home, sizeof(home), "%s/here", user);       /* the user's own folder gets Documents, Pictures, ... on its own */
    assert(!mkdir("zebra", 0700) && !mkdir("B side", 0700)); put("alpha", "hello");
    assert(files_app_open(home) >= 0); h_frame();
    navigation(home); searching(); changes(home); opening(home); compressing();
    h_press(UI_ID(VIEW, 1)); assert(view == 1); h_frame(); h_press(ITEM_OF("zebra")); assert(marked_count() == 1); h_press(UI_ID(VIEW, 0));
    host_close(); puts("AURORA FILE HISTORY PASSED"); fflush(stdout); return 0;
}
