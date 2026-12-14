/* Windows games on the Aurora desktop (games round, play).
 *
 * 1. Where Windows programs live. The system disk is small (FAT32: no file of 4 GiB, a Wine prefix of 1.3 GB, a
 *    gigabyte free); the games disk (arch/x86_64/games_disk.py) is an ext4 volume the kernel mounts at /games when the
 *    launcher attached one. With a writable games disk the session's Wine prefix is /games/wine: WINEPREFIX is set in
 *    Aurora's environment, so everything started from the desktop - a double-clicked setup.exe, Launchpad, Spotlight,
 *    a Terminal, xdg-open from the browser - installs to and runs from the big disk without the user doing anything;
 *    "C:\Program Files" is /games/wine/drive_c/Program Files. Without a games disk nothing changes: ~/.wine on the
 *    system disk, as before. Programs installed earlier keep working either way: winemenubuilder writes the prefix
 *    into each Launchpad entry (Exec=env WINEPREFIX="..." wine ...), and an entry whose prefix is not there (the games
 *    disk is not attached today) is left out of Launchpad and Spotlight (aurora_wineapps.c).
 * 2. Frames. Every client's content commits are counted; the control socket command "frames" lists them
 *    ("client pid=P frames=N first_ms=A last_ms=B size=WxH" per client, then "now_ms=T"). Two readings give the
 *    frame rate a program really presented, whatever API it draws with. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "aurora_control.h"
#include "aurora_games.h"

static bool games_disk;
bool aurora_games_disk(void) { return games_disk; }

/* ---- frames per client ---- */
struct frames { struct wl_client* client; pid_t pid; unsigned long long count; long long first_ms, last_ms; int width, height; struct wl_listener gone; };
static struct frames table[48];
static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void client_gone(struct wl_listener* listener, void* data) {
    (void)data; struct frames* f = wl_container_of(listener, f, gone);
    wl_list_remove(&f->gone.link); memset(f, 0, sizeof(*f));
}
void aurora_games_frame(struct wl_client* client, int width, int height) {
    if (!client) return;
    struct frames* f = NULL; struct frames* spare = NULL;
    for (unsigned i = 0; i < sizeof(table) / sizeof(*table); i++) {
        if (table[i].client == client) { f = &table[i]; break; }
        if (!table[i].client && !spare) spare = &table[i];
    }
    long long now = now_ms();
    if (!f) {
        if (!spare) return;                               /* more clients than slots: the later ones are not counted */
        f = spare; f->client = client; f->first_ms = now; f->count = 0;
        uid_t uid; gid_t gid; wl_client_get_credentials(client, &f->pid, &uid, &gid);
        f->gone.notify = client_gone; wl_client_add_destroy_listener(client, &f->gone);
    }
    f->count++; f->last_ms = now;
    if (width >= 64 && height >= 64) { f->width = width; f->height = height; }   /* a window's content, not a cursor or an icon */
}
static bool control_frames(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t size) {
    (void)args; (void)body; (void)error; (void)size;
    for (unsigned i = 0; i < sizeof(table) / sizeof(*table); i++) if (table[i].client)
        aurora_control_print(reply, "client pid=%d frames=%llu first_ms=%lld last_ms=%lld size=%dx%d\n", (int)table[i].pid, table[i].count,
                             table[i].first_ms, table[i].last_ms, table[i].width, table[i].height);
    aurora_control_print(reply, "now_ms=%lld\n", now_ms());
    return true;
}

/* ---- the session's Wine prefix ---- */
void aurora_games_init(void) {
    aurora_control_register("frames", false, control_frames);
    struct stat root, games; struct statfs fs; const char* why = NULL;
    if (stat("/", &root) || stat(AURORA_GAMES_ROOT, &games) || !S_ISDIR(games.st_mode)) why = "no /games folder";
    else if (games.st_dev == root.st_dev) why = "no games disk attached";
    else if (statfs(AURORA_GAMES_ROOT, &fs) || fs.f_type != 0xEF53) why = "/games is not an ext4 volume";
    else if ((fs.f_flags & 1) || access(AURORA_GAMES_ROOT, W_OK | X_OK)) why = "the games disk is read-only";
    else if (games.st_uid != getuid()) why = "the games disk belongs to another user";
    games_disk = !why;
    const char* set = getenv("WINEPREFIX");
    if (games_disk && !(set && set[0])) setenv("WINEPREFIX", AURORA_GAMES_PREFIX, 1);
    /* Mesa keeps compiled shaders on disk (up to 1 GB by default, in ~/.cache on the small system disk): with a games
     * disk they go there, so a game's second start does not compile them again and the system disk does not fill. */
    if (games_disk && (!mkdir(AURORA_GAMES_ROOT "/.cache", 0700) || errno == EEXIST)) setenv("MESA_SHADER_CACHE_DIR", AURORA_GAMES_ROOT "/.cache", 0);
    if (games_disk) printf("[64] AURORA GAMES disk=%s free_mb=%llu prefix=%s\n", AURORA_GAMES_ROOT, (unsigned long long)fs.f_bavail * (unsigned long long)fs.f_bsize >> 20, getenv("WINEPREFIX"));
    else printf("[64] AURORA GAMES disk=none (%s): Windows programs use the system disk\n", why);
    fflush(stdout);
}
