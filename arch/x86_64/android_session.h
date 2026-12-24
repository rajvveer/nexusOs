/* android-session: Android apps on the NexusOS desktop (included by android_user.c; the same program).
 *
 * The Android disk (ext4, label nexus-android, mounted at /android by /etc/fstab) holds the container root
 * /android/rootfs (a Waydroid image) and this program as /android/nexus/bin/android-session, set-user-ID root and
 * executable by the desktop user's group only: on a FAT32 system disk nothing else can start a root process after
 * boot. The container never sees /android/nexus (its root is /android/rootfs).
 *
 *   android-session daemon [--start] [--size WxH] [--density DPI] [--idle-stop SECONDS]
 *        The desktop's Android, started by Aurora at login. Root: prepares and starts the container on demand (--start:
 *        at once), listens on /run/android/control (the desktop user's only), follows Android's boot, launches apps,
 *        keeps the user's app list (~/.local/share/applications/android/<package>.desktop, icons from Android's
 *        /data/icons) up to date and stops Android when the desktop's Wayland socket goes (logout). --size: the Android
 *        display (every app window has that size: Waydroid's multi-window mode), --density its DPI.
 *        Idle stop: Android also stops once no Android window was open for --idle-stop seconds (default 600; 0: never;
 *        /nexus/android-idle-stop, written by the administrator, overrides it), unless it plays sound (music whose
 *        window was closed). Only Aurora knows the windows: it keeps a "watch" request open, tells the window count
 *        ("windows N") and hears Android's state ("state stopped|starting|running": its menu bar item); without it
 *        Android never stops for idleness.
 *   android-session launch PACKAGE | fullui | apps | status | start | stop | quit | install FILE.apk | uninstall PACKAGE
 *        A client (privileges dropped first): one request to the daemon, which it starts when none runs. install
 *        passes the opened file (the user's own access), never a path the root daemon would open.
 *   android-session idle SECONDS
 *        The idle stop of this session (0: never), until the daemon ends.
 *
 * The daemon talks to Android through binder (android_binder.h: WayDroidService's IPlatform), as Waydroid's host tool:
 * launch = waydroid.active_apps PACKAGE + launchApp + the immersive policy; the hwcomposer (multi-window mode, see
 * tests/android_image.py) then shows each Android task as an xdg_toplevel "waydroid.<package>". */
#ifndef ANDROID_SESSION_H
#define ANDROID_SESSION_H
#include <ctype.h>
#include <grp.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/resource.h>

#define DISK_ROOT "/android"
#define RUN_DIR "/run/android"
#define CONTROL_PATH "/run/user/1000/android-session"   /* the desktop user's runtime folder: theirs on a FAT32 desktop disk too */
#define RUN_DIR_USER "/run/user/1000/android-session.d"   /* a FAT32 desktop disk: only the user's folders take writes, root's too */
#define APPS_SUBDIR "/.local/share/applications/android"
#define ANDROID_ENTRY "nexus.android.desktop"   /* not a package's: package names have no "nexus.android" */
#define BOOT_LIMIT 900.0   /* seconds a first boot (dexopt of every app) may take */

static uid_t user_uid; static gid_t user_gid; static char user_home[256];
static char user_xdg[128], user_display[64];
static pid_t keeper;                       /* the container's keeper: its mount namespace, init's parent */
static double keeper_started, booted_at; static bool booted, apps_synced; static unsigned boots;
static int display_w, display_h, display_dpi;
struct listed_app { char name[128], package[160]; };
static struct listed_app listed[256]; static int listed_count = -1;
static char pending[8][160]; static int pending_count; static bool pending_fullui;
static int pending_apk[8]; static int pending_apk_count;   /* APKs opened before Android booted (descriptors of the user's files) */
static struct listed_app known[256]; static int known_count = -1;   /* the previous app list: new entries = installed apps */
static void notify_at(const char* dir, const char* summary, const char* body);
static int stage_install(int apk, const char** why);
static double last_check; static long long icons_stamp = -1;
#define IDLE_STOP 600   /* seconds without an Android window before Android stops to give its memory back */
static int idle_limit = IDLE_STOP;
static int watcher = -1;             /* Aurora's "watch" request, kept open: Android's state to it, its window count from it */
static int shown_windows = -1;       /* Android windows on the desktop as Aurora counts them (-1: unknown, never idle) */
static double last_used;             /* Android was last in use: a window, a request, its boot, sound */
static const char* sent_state;
static char watch_text[128]; static size_t watch_used;

static bool valid_package(const char* s) {
    size_t n = strlen(s); if (!n || n > 150 || !strchr(s, '.')) return false;
    for (const char* c = s; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '_')) return false;
    return true;
}
static bool safe_token(const char* s, size_t max) {   /* WAYLAND_DISPLAY and the like: a plain file name */
    size_t n = strlen(s); if (!n || n > max || s[0] == '.') return false;
    for (const char* c = s; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_' || *c == '.')) return false;
    return true;
}
static bool test_console;   /* a test disk (/nexus/test-android or /nexus/android-console): the log stays on the console */
static char run_dir[64] = RUN_DIR;
static void log_open(void) {
    if (test_console) return;
    char path[96]; snprintf(path, sizeof(path), "%s/session.log", run_dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0640);
    if (fd < 0) return;
    if (fchown(fd, 0, user_gid)) {}
    dup2(fd, 1); dup2(fd, 2); close(fd);
}
static void log_trim(void) {   /* the log stays small: start over past 2 MiB */
    if (test_console) return;
    struct stat st; if (!fstat(1, &st) && st.st_size > (2 << 20)) { if (ftruncate(1, 0)) {} lseek(1, 0, SEEK_SET); say("log restarted"); }
}

/* ---- the container ---- */
/* waydroid.prop (Waydroid's session properties, loaded by init at boot): the display size and density of this desktop */
static void write_props(void) {
    char path[512]; at(path, sizeof(path), "vendor/waydroid.prop");
    FILE* f = fopen(path, "r"); if (!f) { say("no %s", path); return; }
    char text[8192] = ""; size_t used = 0; char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "persist.waydroid.width=", 23) || !strncmp(line, "persist.waydroid.height=", 24) ||
            !strncmp(line, "ro.sf.lcd_density=", 18) || !strncmp(line, "waydroid.active_apps=", 21) ||
            !strncmp(line, "persist.waydroid.multi_windows=", 31)) continue;
        size_t n = strlen(line); if (used + n + 1 >= sizeof(text)) break;
        memcpy(text + used, line, n); used += n; text[used] = 0;
    }
    fclose(f);
    char extra[256]; int n = snprintf(extra, sizeof(extra), "waydroid.active_apps=none\npersist.waydroid.multi_windows=true\nro.sf.lcd_density=%d\n", display_dpi ? display_dpi : 160);
    if (display_w && display_h) n += snprintf(extra + n, sizeof(extra) - (size_t)n, "persist.waydroid.width=%d\npersist.waydroid.height=%d\n", display_w, display_h);
    char temp[520]; snprintf(temp, sizeof(temp), "%s.new", path);
    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) { say("cannot write %s: %s", temp, strerror(errno)); return; }
    bool ok = write(fd, text, used) == (ssize_t)used && write(fd, extra, (size_t)n) == n;
    close(fd);
    if (!ok || rename(temp, path)) { say("cannot replace %s", path); unlink(temp); }
}
static volatile sig_atomic_t quit_requested;   /* SIGTERM, or Aurora's "quit" at shut down (it cannot signal root) */
static volatile pid_t keeper_init;   /* the keeper's Android init: SIGTERM ends it at once (whether or not waitpid restarts) */
static void keeper_stop(int signal_number) { (void)signal_number; if (keeper_init > 0) kill(keeper_init, SIGKILL); }
static void container_start(void) {
    if (keeper > 0) return;
    write_props();
    booted = apps_synced = false; keeper_started = now(); boots++;
    pid_t pid = fork();
    if (pid < 0) { say("FAIL fork: %s", strerror(errno)); return; }
    if (pid == 0) {
        /* the keeper: the container's mount namespace and init's parent; SIGTERM stops Android at once */
        /* None of the daemon's descriptors (they are close-on-exec, and the keeper does not exec): a launch request's
         * client read to EOF -- its "Starting Android" notice showed when Android stopped --, Aurora's link, the
         * control socket, the daemon's lock and its binder. */
        for (int fd = 3; fd < 1024; fd++) close(fd);
        ab_fd = -1;
        setpriority(PRIO_PROCESS, 0, 5);   /* the desktop stays first while Android boots */
        struct sigaction stop = {.sa_handler = keeper_stop}; sigaction(SIGTERM, &stop, NULL);
        pid_t init = container_setup(user_xdg, user_display, false, test_console);   /* tests: probe the socket as uid 1000 */
        if (init < 0) _exit(3);
        keeper_init = init;
        if (test_console && fork_inside() == 0) {   /* test disks: Android's own log (logcat) on the console too, as the test launcher shows it */
            signal(SIGTERM, SIG_DFL);
            for (int i = 0; i < 600 && logcat_fd < 0; i++) { logcat_start(); if (logcat_fd < 0) sleep(1); }
            while (logcat_fd >= 0) { struct pollfd p = {logcat_fd, POLLIN, 0}; poll(&p, 1, 1000); logcat_forward(); }
            _exit(0);
        }
        int status = 0;
        for (;;) {
            pid_t r = waitpid(init, &status, 0);
            if (r == init) break;
            if (r < 0 && errno == EINTR) { kill(init, SIGKILL); continue; }   /* SIGTERM: init and with it the namespace */
            if (r < 0) break;
        }
        say("container ended: status 0x%x", status);
        _exit(0);
    }
    keeper = pid; say("container starting (keeper %d, boot %u)", pid, boots);
}
static void drop_pending_installs(void) {   /* Android stopped before it booted: the APKs it was to install */
    for (int i = 0; i < pending_apk_count; i++) close(pending_apk[i]);
    if (pending_apk_count) say("%d install(s) dropped: Android stopped before it booted", pending_apk_count);
    pending_apk_count = 0;
}
/* Android's own shutdown, as its power menu does it: ShutdownActivity (started by the platform service, in system_server)
 * calls PowerManager.shutdown, and system_server's ShutdownThread saves what it keeps in memory (app ops, usage and
 * battery stats, package restrictions, ...) before init's reboot(2) ends the container. sys.powerctl alone skips all of
 * that -- init has no /data mount of its own here, so it reboots at once and every process is SIGKILLed --: it is the
 * fallback (no ShutdownActivity, or Android still running after 20 s), then SIGTERM to the keeper (init and with it the
 * namespace) at 25 s. Android that has not finished booting is ended at once. */
static void container_stop(void) {
    drop_pending_installs();
    pending_count = 0; pending_fullui = false;   /* apps asked for before the stop: not opened by a later start */
    if (keeper <= 0) return;
    double began = now(); bool asked = false;
    if (booted) {
        char who[64] = "";
        int r = ab_launch_intent("com.android.internal.intent.action.REQUEST_SHUTDOWN", "", who, sizeof(who));
        asked = !r && !strcmp(who, "android");
        if (!asked) { say("Android's shutdown not started (%d, %s): sys.powerctl", r, who[0] ? who : "no activity"); ab_setprop("sys.powerctl", "shutdown"); }
    }
    say("stopping Android%s", asked ? " (its own shutdown)" : "");
    for (int i = 0; booted && i < 250; i++) {   /* 25 s */
        if (waitpid(keeper, NULL, WNOHANG) == keeper) { keeper = 0; break; }
        if (i == 200 && asked) { say("Android's shutdown takes long: sys.powerctl"); ab_setprop("sys.powerctl", "shutdown"); }
        usleep(100000);
    }
    if (keeper > 0) { kill(keeper, SIGTERM); waitpid(keeper, NULL, 0); keeper = 0; }
    /* a new binder process for the next start: none of this one's handles (Android's services that died) is kept */
    ab_close(); ab_platform_handle = 0; booted = apps_synced = false;
    say("Android stopped in %.1f s", now() - began);
}

/* ---- the user's app list: .desktop entries Aurora lists in Launchpad and Spotlight ---- */
static void collect_app(const struct ab_app* app, void* data) {
    (void)data;
    if (!app->launcher || listed_count >= (int)(sizeof(listed) / sizeof(*listed)) || !valid_package(app->package)) return;
    if (!strcmp(app->package, "com.android.launcher3")) return;   /* Android's home screen: never a window (hwcomposer) */
    if (!strcmp(app->package, "com.android.inputmethod.latin")) return;   /* the on-screen keyboard's settings: Android Settings has them */
    struct listed_app* a = &listed[listed_count++];
    snprintf(a->package, sizeof(a->package), "%s", app->package);
    if (!strcmp(app->package, "com.android.settings")) snprintf(a->name, sizeof(a->name), "Android Settings");
    else snprintf(a->name, sizeof(a->name), "%s", app->name[0] ? app->name : app->package);
    for (char* c = a->name; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
}
/* listed: Android's app list was read (sync_apps): entries for it, others removed; else only the Android entry (the
 * entries of earlier sessions stay listed while Android is not running). */
static void write_entries(bool listed_now) {
    if (!user_home[0]) return;
    int count = listed_now && listed_count > 0 ? listed_count : 0;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {   /* as the user: the files are theirs, and a symlink in their home cannot redirect root */
        if (setgroups(0, NULL) || setgid(user_gid) || setuid(user_uid)) _exit(1);
        char dir[512]; snprintf(dir, sizeof(dir), "%s/.local", user_home); mkdir(dir, 0755);
        snprintf(dir, sizeof(dir), "%s/.local/share", user_home); mkdir(dir, 0755);
        snprintf(dir, sizeof(dir), "%s/.local/share/applications", user_home); mkdir(dir, 0755);
        snprintf(dir, sizeof(dir), "%s%s", user_home, APPS_SUBDIR); mkdir(dir, 0755);
        char self[256]; ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0) snprintf(self, sizeof(self), DISK_ROOT "/nexus/bin/android-session"); else self[n] = 0;
        {   /* "Android": the whole Android home screen (and the way to Android before its first boot lists the apps) */
            char file[700], text[800]; snprintf(file, sizeof(file), "%s/" ANDROID_ENTRY, dir);
            int len = snprintf(text, sizeof(text), "[Desktop Entry]\nType=Application\nName=Android\nExec=%s fullui\nIcon=" DISK_ROOT "/nexus/android.png\n"
                               "Categories=X-Android-App;\n", self);
            int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
            if (fd >= 0) { if (write(fd, text, (size_t)len) != len) {} close(fd); }
        }
        for (int i = 0; i < count; i++) {
            char file[700], text[1500], old[1500];
            snprintf(file, sizeof(file), "%s/%s.desktop", dir, listed[i].package);
            int len = snprintf(text, sizeof(text), "[Desktop Entry]\nType=Application\nName=%s\nExec=%s launch %s\nIcon=%s/data/icons/%s.png\n"
                               "Categories=X-Android-App;\nX-Android-Package=%s\n", listed[i].name, self, listed[i].package, root,
                               listed[i].package, listed[i].package);
            int fd = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            ssize_t have = fd >= 0 ? read(fd, old, sizeof(old)) : -1; if (fd >= 0) close(fd);
            if (have == len && !memcmp(old, text, (size_t)len)) continue;
            char temp[720]; snprintf(temp, sizeof(temp), "%s.new", file);
            fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
            if (fd < 0) continue;
            bool ok = write(fd, text, (size_t)len) == len; close(fd);
            if (!ok || rename(temp, file)) unlink(temp);
        }
        DIR* d = listed_now ? opendir(dir) : NULL;   /* apps that went */
        for (struct dirent* e; d && (e = readdir(d));) {
            size_t len = strlen(e->d_name); if (len < 9 || strcmp(e->d_name + len - 8, ".desktop")) continue;
            bool keep = !strcmp(e->d_name, ANDROID_ENTRY);
            for (int i = 0; i < count && !keep; i++) keep = strlen(listed[i].package) == len - 8 && !strncmp(e->d_name, listed[i].package, len - 8);
            if (!keep) { char file[700]; snprintf(file, sizeof(file), "%s/%s", dir, e->d_name); unlink(file); }
        }
        if (d) closedir(d);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}
/* first: the first list after a boot, which waits until Android's user 0 is unlocked: before, PackageManager lists only
 * its direct-boot-aware apps (2 of them; the next list then "installed" the other 11). False: not taken yet. */
static bool sync_apps_list(bool first) {
    listed_count = 0;
    int n = ab_apps(collect_app, NULL);
    if (n < 0) { say("app list: %d", n); listed_count = -1; return false; }
    if (first && listed_count < 3 && now() - booted_at < 90) return false;
    say("APPS %d listed (%d launchable)", n, listed_count);
    write_entries(true);
    for (int i = 0; known_count >= 0 && i < listed_count; i++) {   /* an app that was not there before: just installed */
        bool seen = false; for (int j = 0; j < known_count && !seen; j++) seen = !strcmp(known[j].package, listed[i].package);
        if (seen) continue;
        char body[256]; snprintf(body, sizeof(body), "%s is ready in Launchpad.", listed[i].name);
        say("INSTALLED %s (%s)", listed[i].package, listed[i].name); notify_at(user_xdg, "App installed", body);
    }
    memcpy(known, listed, sizeof(listed[0]) * (size_t)listed_count); known_count = listed_count;
    return true;
}
static void sync_apps(void) { sync_apps_list(false); }
static long long icons_mtime(void);
static void first_app_list(void) {
    if (!booted || apps_synced) return;
    char unlocked[8] = ""; ab_getprop("sys.user.0.ce_available", "", unlocked, sizeof(unlocked));
    if (strcmp(unlocked, "true") && now() - booted_at < 90) return;
    if (sync_apps_list(true)) { apps_synced = true; icons_stamp = icons_mtime(); }
}
static long long icons_mtime(void) {
    char path[512]; at(path, sizeof(path), "data/icons"); struct stat st;
    return stat(path, &st) ? -1 : (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
}

/* A notice in Aurora (aurora_services.c: one datagram "app\x1fsummary\x1fbody" to <runtime dir>/aurora-notify). */
static void notify_at(const char* dir, const char* summary, const char* body) {
    if (!dir || dir[0] != '/') return;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if ((size_t)snprintf(address.sun_path, sizeof(address.sun_path), "%s/aurora-notify", dir) >= sizeof(address.sun_path)) return;
    char text[512]; int n = snprintf(text, sizeof(text), "Android\x1f%s\x1f%s", summary, body); if (n <= 0) return;
    if (n >= (int)sizeof(text)) n = (int)sizeof(text) - 1;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0); if (fd < 0) return;
    if (sendto(fd, text, (size_t)n, MSG_NOSIGNAL, (struct sockaddr*)&address, sizeof(address)) < 0) {}
    close(fd);
}

/* ---- launching ---- */
static int launch_now(const char* package) {
    int status = ab_setprop("waydroid.active_apps", package);
    ab_settings_put_string(2, "policy_control", "immersive.full=*");   /* one window per app, without Android's bars */
    if (!status) status = ab_launch(package);
    say("LAUNCH %s: %d", package, status);
    return status;
}
/* An app opens once Android lists its apps (first_app_list: user 0 unlocked), or 90 s after the boot. Before the
 * unlock PackageManager knows only direct-boot-aware apps, so IPlatform launchApp of any other one does nothing (no
 * launch intent): a launch sent at sys.boot_completed was lost when the unlock came a second later. */
static bool launch_ready(void) { return booted && (apps_synced || now() - booted_at >= 90); }
static void launch_pending(void) {
    if (!pending_count || !launch_ready()) return;
    for (int i = 0; i < pending_count; i++) launch_now(pending[i]);
    pending_count = 0;
}
static int show_fullui(void) {   /* Android's own home screen and bars, in one window */
    ab_settings_put_string(2, "policy_control", "null*");
    int status = ab_setprop("waydroid.active_apps", "Waydroid"); say("FULLUI: %d", status); return status;
}
/* The Android disk's APKs in /nexus/preinstall (android_disk.py: the F-Droid app store): installed once, after a boot,
 * as user apps (they update themselves; uninstalled, they stay away: ".installed-NAME" remembers the install). */
static void preinstall(void) {
    DIR* d = opendir(DISK_ROOT "/nexus/preinstall"); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (e->d_name[0] == '.' || n < 5 || n > 100 || strcmp(e->d_name + n - 4, ".apk")) continue;
        char apk[256], marker[256]; snprintf(apk, sizeof(apk), DISK_ROOT "/nexus/preinstall/%s", e->d_name);
        snprintf(marker, sizeof(marker), DISK_ROOT "/nexus/preinstall/.installed-%s", e->d_name);
        if (!access(marker, F_OK)) continue;
        int fd = open(apk, O_RDONLY | O_CLOEXEC | O_NOFOLLOW); if (fd < 0) continue;
        const char* why = ""; int result = stage_install(fd, &why); close(fd);
        say("PREINSTALL %s: %d", e->d_name, result);
        if (!result) { int m = open(marker, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644); if (m >= 0) close(m); }
    }
    closedir(d);
}
/* NexusOS's time zone (/etc/timezone, else the /etc/localtime link) for Android too: its clock, alarms and the night
 * "Sleeping" Do Not Disturb schedule follow the desktop's local time, not UTC. Set after every boot when they differ. */
static bool zone_name(char* out, size_t size) {
    char text[128] = ""; FILE* f = fopen("/etc/timezone", "r");
    if (f) { if (!fgets(text, sizeof(text), f)) text[0] = 0; fclose(f); }
    text[strcspn(text, " \t\r\n")] = 0;
    if (!text[0]) {
        char link[256]; ssize_t n = readlink("/etc/localtime", link, sizeof(link) - 1);
        if (n > 0) { link[n] = 0; const char* z = strstr(link, "zoneinfo/"); if (z) snprintf(text, sizeof(text), "%s", z + 9); }
    }
    size_t n = strlen(text);
    if (!n || n >= size || text[0] == '/' || strstr(text, "..")) return false;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)text[i]) && !strchr("_+-/", text[i])) return false;
    memcpy(out, text, n + 1); return true;
}
static void sync_timezone(void) {
    char zone[64], current[64] = "";
    if (!zone_name(zone, sizeof(zone))) return;
    ab_getprop("persist.sys.timezone", "", current, sizeof(current));
    if (!strcmp(zone, current)) return;
    int status = ab_set_timezone(zone);
    say("TIMEZONE %s (Android had %s): %d%s%s", zone, current[0] ? current : "none", status, status ? " " : "", status ? ab_error : "");
}
static void boot_progress(void) {
    if (keeper <= 0 || booted) return;
    if (!ab_platform()) return;
    char done[8] = ""; if (ab_getprop("sys.boot_completed", "", done, sizeof(done)) || strcmp(done, "1")) return;
    booted = true; booted_at = last_used = now(); say("BOOTED in %.1f s", booted_at - keeper_started);
    ab_settings_put_string(2, "policy_control", "immersive.full=*");   /* apps without Android's status and navigation bars */
    if (pending_fullui) { show_fullui(); pending_fullui = false; }
    sync_timezone();
    { int status = ab_stream_volume_max(3); say("VOLUME media at its maximum: %d%s%s", status, status ? " " : "", status ? ab_error : ""); }
    preinstall();
    for (int i = 0; i < pending_apk_count; i++) {
        const char* why = ""; if (stage_install(pending_apk[i], &why)) notify_at(user_xdg, "App not installed", why);
        close(pending_apk[i]);
    }
    pending_apk_count = 0;
}

/* ---- the control socket ---- */
static void reply(int fd, const char* format, ...) {
    char text[16384]; va_list list; va_start(list, format); int n = vsnprintf(text, sizeof(text), format, list); va_end(list);
    if (n > (int)sizeof(text) - 1) n = (int)sizeof(text) - 1;
    for (int done = 0; done < n;) { ssize_t w = write(fd, text + done, (size_t)(n - done)); if (w <= 0) break; done += (int)w; }
}
static int receive_request(int fd, char* line, size_t size, int* passed) {
    char control[CMSG_SPACE(sizeof(int))]; struct iovec iov = {line, size - 1};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 3000) <= 0) return -1;
    ssize_t n = recvmsg(fd, &message, MSG_CMSG_CLOEXEC); if (n <= 0) return -1;
    line[n] = 0; line[strcspn(line, "\r\n")] = 0;
    struct cmsghdr* c = CMSG_FIRSTHDR(&message);   /* room for one descriptor: more are cut off (MSG_CTRUNC) and closed */
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len >= CMSG_LEN(sizeof(int))) memcpy(passed, CMSG_DATA(c), sizeof(int));
    return 0;
}
static unsigned install_serial;
/* Copies the user's APK (a descriptor they opened) into Android's /data/waydroid_tmp and asks Android to install it
 * (IPlatform installApp: PackageManager, as `waydroid app install`); 0 or a negative error, with *why set. */
static int stage_install(int apk, const char** why) {
    struct stat st; if (fstat(apk, &st)) { *why = "not an APK file"; return -1; }
    char inside[128], path[640]; snprintf(inside, sizeof(inside), "/data/waydroid_tmp/nexus-install-%u.apk", ++install_serial);
    at(path, sizeof(path), inside + 1);
    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (out < 0) { *why = "cannot stage the APK"; return -1; }
    char buffer[65536]; ssize_t n; bool ok = true;
    if (lseek(apk, 0, SEEK_SET) < 0) {}
    while ((n = read(apk, buffer, sizeof(buffer))) > 0) if (write(out, buffer, (size_t)n) != n) { ok = false; break; }
    if (n < 0) ok = false;
    if (fchown(out, 1000, 1000)) {}
    close(out);
    if (!ok) { unlink(path); *why = "cannot copy the APK"; return -1; }
    int result = ab_install(inside);
    say("INSTALL %s (%lld bytes): %d", inside, (long long)st.st_size, result);
    if (result < 0) *why = "Android refused the install";
    return result < 0 ? result : 0;
}
static void install_apk(int client, int apk) {
    struct stat st; char magic[4] = {0};
    if (apk < 0 || fstat(apk, &st) || !S_ISREG(st.st_mode) || st.st_size <= 22 || st.st_size > (4LL << 30) ||
        pread(apk, magic, 4, 0) != 4 || memcmp(magic, "PK\3\4", 4)) { reply(client, "error not an APK file\n"); return; }
    if (!booted) {   /* Android starts; the install follows its boot */
        if (pending_apk_count >= (int)(sizeof(pending_apk) / sizeof(*pending_apk))) { reply(client, "error too many installs waiting\n"); return; }
        int copy = fcntl(apk, F_DUPFD_CLOEXEC, 3); if (copy < 0) { reply(client, "error %s\n", strerror(errno)); return; }
        pending_apk[pending_apk_count++] = copy; container_start(); reply(client, "ok installing when Android is ready\n"); return;
    }
    const char* why = ""; int result = stage_install(apk, &why);
    if (result) reply(client, "error %s (%d)\n", why, result); else reply(client, "ok installing\n");
}
/* The control socket goes by the desktop user's number, which Android's system user has too. The container does not see the
 * runtime folder it is in (container_setup hands over the Wayland socket alone); requests come from this PID namespace only. */
static bool host_process(pid_t pid) {
    char path[64], mine[64], theirs[64]; if (pid <= 0) return false;
    snprintf(path, sizeof(path), "/proc/%d/ns/pid", (int)pid);
    ssize_t a = readlink("/proc/self/ns/pid", mine, sizeof(mine)), b = readlink(path, theirs, sizeof(theirs));
    return a > 0 && a == b && !memcmp(mine, theirs, (size_t)a);
}
/* Android plays sound: one of its processes holds the kernel's playback PCM open (Android's audio HAL closes it in
 * standby, seconds after the last sound). Music whose window was closed keeps Android running. */
static bool android_playing(void) {
    DIR* d = opendir("/proc"); if (!d) return false;
    bool playing = false;
    for (struct dirent* e; !playing && (e = readdir(d));) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9' || host_process(atoi(e->d_name))) continue;   /* Android's processes only */
        char path[64]; snprintf(path, sizeof(path), "/proc/%s/fd", e->d_name);
        DIR* f = opendir(path); if (!f) continue;
        for (struct dirent* g; !playing && (g = readdir(f));) {
            char link[96], target[256]; if (g->d_name[0] == '.') continue;
            snprintf(link, sizeof(link), "%s/%s", path, g->d_name);
            ssize_t n = readlink(link, target, sizeof(target) - 1); if (n <= 0) continue;
            target[n] = 0; playing = strstr(target, "snd/pcmC") && target[n - 1] == 'p';
        }
        closedir(f);
    }
    closedir(d);
    return playing;
}
static void idle_check(void) {
    if (idle_limit <= 0 || keeper <= 0 || !booted || shown_windows || pending_count || pending_fullui || pending_apk_count) return;
    if (now() - last_used < idle_limit) return;
    if (android_playing()) { last_used = now(); say("IDLE: no Android window, but Android plays sound: it keeps running"); return; }
    say("IDLE: no Android window for %d s: stopping Android", idle_limit);
    container_stop();
    char body[200]; bool minutes = idle_limit % 60 == 0;
    snprintf(body, sizeof(body), "No Android app was open for %d %s, so Android stopped to free memory. Opening an Android app starts it again.",
             minutes ? idle_limit / 60 : idle_limit, minutes ? (idle_limit == 60 ? "minute" : "minutes") : "seconds");
    notify_at(user_xdg, "Android stopped", body);
}
/* Aurora's link: "windows N" (its count of Android windows) and "stop" (its menu bar item, the app menu's Stop Android) */
static void watcher_drop(void) { if (watcher >= 0) close(watcher); watcher = -1; shown_windows = -1; }
static void watcher_read(void) {
    ssize_t n = read(watcher, watch_text + watch_used, sizeof(watch_text) - 1 - watch_used);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) { say("desktop link closed"); watcher_drop(); return; }
    watch_used += (size_t)n; watch_text[watch_used] = 0;
    char* line = watch_text;
    for (char* end; (end = strchr(line, '\n')); line = end + 1) {
        *end = 0; int count;
        if (sscanf(line, "windows %d", &count) == 1 && count >= 0) { if (count || shown_windows) last_used = now(); shown_windows = count; }
        else if (!strcmp(line, "stop")) { say("STOP asked by the desktop"); container_stop(); }
    }
    watch_used = strlen(line); memmove(watch_text, line, watch_used + 1);
    if (watch_used == sizeof(watch_text) - 1) watch_used = 0;   /* no line is that long */
}
static void publish_state(void) {   /* to Aurora: its menu bar item shows a running Android */
    const char* state = keeper <= 0 ? "stopped" : booted ? "running" : "starting";
    if (watcher < 0 || state == sent_state) return;
    char line[32]; int n = snprintf(line, sizeof(line), "state %s\n", state);
    if (send(watcher, line, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL) != n) { say("desktop link: %s", strerror(errno)); watcher_drop(); return; }
    sent_state = state;
}
/* false: the client's socket is closed by the caller; true: it is kept (Aurora's link) */
static bool handle_client(int client) {
    struct ucred peer; socklen_t size = sizeof(peer);
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &size) || (peer.uid != user_uid && peer.uid != 0) || !host_process(peer.pid)) {
        reply(client, "error not allowed\n"); return false; }
    char line[600]; int passed = -1;
    if (receive_request(client, line, sizeof(line), &passed)) return false;
    char verb[32] = "", arg[512] = ""; sscanf(line, "%31s %511s", verb, arg);
    static const char* const passive[] = {"status", "apps", "stop", "quit", "watch", "idle"};   /* the others use Android */
    bool use = true; for (unsigned i = 0; i < sizeof(passive) / sizeof(*passive); i++) if (!strcmp(verb, passive[i])) use = false;
    if (use) last_used = now();
    if (!strcmp(verb, "watch")) {   /* Aurora: the link stays open (daemon_main polls it); its first line is Android's state */
        if (passed >= 0) close(passed);
        watcher_drop(); watcher = client; watch_used = 0; sent_state = NULL;
        int flags = fcntl(client, F_GETFL); if (flags >= 0) fcntl(client, F_SETFL, flags | O_NONBLOCK);
        publish_state(); return true;   /* kept, or closed already by publish_state's watcher_drop */
    }
    if (!strcmp(verb, "status")) {
        reply(client, "ok %s apps=%d boot=%.0f windows=%d idle=%.0f/%d\n", keeper <= 0 ? "stopped" : booted ? "running" : "starting", listed_count,
              keeper > 0 ? now() - keeper_started : 0.0, shown_windows, keeper > 0 && booted ? now() - last_used : 0.0, idle_limit);
    } else if (!strcmp(verb, "start")) {
        container_start(); reply(client, booted ? "ok running\n" : "ok starting\n");
    } else if (!strcmp(verb, "launch")) {
        if (!valid_package(arg)) reply(client, "error bad package name\n");
        else if (launch_ready()) reply(client, launch_now(arg) ? "error launch failed\n" : "ok launched\n");
        else {
            bool queued = false; for (int i = 0; i < pending_count; i++) if (!strcmp(pending[i], arg)) queued = true;
            if (!queued && pending_count < 8) snprintf(pending[pending_count++], sizeof(pending[0]), "%s", arg);
            container_start(); reply(client, "ok starting\n");
        }
    } else if (!strcmp(verb, "fullui")) {
        if (booted) reply(client, show_fullui() ? "error failed\n" : "ok shown\n");
        else { pending_fullui = true; container_start(); reply(client, "ok starting\n"); }
    } else if (!strcmp(verb, "apps")) {
        char text[16384]; size_t used = 0; text[0] = 0;
        for (int i = 0; i < listed_count && used + 300 < sizeof(text); i++) used += (size_t)snprintf(text + used, sizeof(text) - used, "%s\t%s\n", listed[i].package, listed[i].name);
        reply(client, "ok %d\n%s", listed_count, text);
    } else if (!strcmp(verb, "install")) {
        install_apk(client, passed);
    } else if (!strcmp(verb, "uninstall")) {
        if (!valid_package(arg) || !booted) reply(client, "error cannot uninstall now\n");
        else { int r = ab_remove(arg); say("UNINSTALL %s: %d", arg, r); reply(client, r >= 0 ? "ok removing\n" : "error failed (%d)\n", r); }
    } else if (!strcmp(verb, "stop") || !strcmp(verb, "quit")) {   /* quit: the desktop shuts down, the daemon ends too */
        container_stop(); reply(client, "ok stopped\n"); if (verb[0] == 'q') quit_requested = 1;
    } else if (!strcmp(verb, "idle")) {
        char* end; long seconds = strtol(arg, &end, 10);
        if (!arg[0] || *end || seconds < 0 || seconds > 7 * 86400) reply(client, "error idle SECONDS (0: never)\n");
        else { idle_limit = (int)seconds; say("IDLE STOP %d s", idle_limit); reply(client, "ok idle stop %d s\n", idle_limit); }
    } else reply(client, "error unknown request\n");
    if (passed >= 0) close(passed);
    return false;
}

static void request_quit(int signal_number) { (void)signal_number; quit_requested = 1; }
static int daemon_main(int argc, char** argv) {
    if (geteuid() != 0) { fprintf(stderr, "android-session: not set-user-ID root\n"); return 1; }
    user_uid = getuid(); user_gid = getgid();
    struct passwd* pw = getpwuid(user_uid); const char* home = getenv("HOME");
    if (pw && pw->pw_dir && pw->pw_dir[0] == '/') snprintf(user_home, sizeof(user_home), "%s", pw->pw_dir);
    else if (home && home[0] == '/' && !strstr(home, "/..")) snprintf(user_home, sizeof(user_home), "%s", home);   /* written as the user only */
    /* Waydroid's host user is Android's system user, uid 1000: the desktop's first account */
    if (user_uid != 1000 && user_uid != 0) { fprintf(stderr, "android-session: Android is available to the first account only\n"); return 1; }
    const char* xdg = getenv("XDG_RUNTIME_DIR"); const char* display = getenv("WAYLAND_DISPLAY");
    char expected[64]; snprintf(expected, sizeof(expected), "/run/user/%u", (unsigned)(user_uid ? user_uid : 1000));
    if (!xdg || strcmp(xdg, expected) || !display || !safe_token(display, 32)) { fprintf(stderr, "android-session: no desktop session\n"); return 1; }
    snprintf(user_xdg, sizeof(user_xdg), "%s", xdg); snprintf(user_display, sizeof(user_display), "%s", display);
    /* root in full from here: Android's init and LXC's steps expect real root, not a set-user-ID one */
    if (setgroups(0, NULL) || setresgid(0, 0, 0) || setresuid(0, 0, 0)) { fprintf(stderr, "android-session: cannot become root: %s\n", strerror(errno)); return 1; }
    bool start = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--start")) start = true;
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) { int w, h; if (sscanf(argv[++i], "%dx%d", &w, &h) == 2 && w >= 320 && h >= 320 && w <= 8192 && h <= 8192) { display_w = w; display_h = h; } }
        else if (!strcmp(argv[i], "--density") && i + 1 < argc) { int d = atoi(argv[++i]); if (d >= 80 && d <= 640) display_dpi = d; }
        else if (!strcmp(argv[i], "--idle-stop") && i + 1 < argc) { int s = atoi(argv[++i]); if (s >= 0 && s <= 7 * 86400) idle_limit = s; }
    }
    {   /* the administrator's choice (only root writes /nexus): seconds, 0 never */
        FILE* f = fopen("/nexus/android-idle-stop", "r"); int s;
        if (f) { if (fscanf(f, "%d", &s) == 1 && s >= 0 && s <= 7 * 86400) idle_limit = s; fclose(f); }
    }
    clearenv(); setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
    umask(022); if (chdir("/")) {}
    struct stat st;
    char probe[300]; snprintf(probe, sizeof(probe), "%s/rootfs/init", DISK_ROOT);
    if (!lstat(probe, &st)) snprintf(root, sizeof(root), "%s/rootfs", DISK_ROOT); else snprintf(root, sizeof(root), "%s", DISK_ROOT);
    snprintf(probe, sizeof(probe), "%s/init", root);
    if (lstat(probe, &st)) { fprintf(stderr, "android-session: no Android at %s\n", root); return 1; }
    if (mkdir(RUN_DIR, 0755) && errno == EROFS) snprintf(run_dir, sizeof(run_dir), "%s", RUN_DIR_USER);
    if (mkdir(run_dir, 0755) && errno != EEXIST) { fprintf(stderr, "android-session: %s: %s\n", run_dir, strerror(errno)); return 1; }
    bool own_folder = !strcmp(run_dir, RUN_DIR);   /* /run/android must be root's; the user's runtime folder is theirs anyway */
    if (lstat(run_dir, &st) || !S_ISDIR(st.st_mode) || (own_folder && st.st_uid)) { fprintf(stderr, "android-session: %s is not a folder of root's\n", run_dir); return 1; }
    char lock_path[96]; snprintf(lock_path, sizeof(lock_path), "%s/lock", run_dir);
    int lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) return 0;   /* already running */
    test_console = !access("/nexus/test-android", F_OK) || !access("/nexus/android-console", F_OK);   /* test disks (only the host writes /nexus) */
    log_open(); setsid();
    int kmsg = test_console ? open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC) : -1;   /* tests: Android's init log too */
    if (kmsg >= 0) lseek(kmsg, 0, SEEK_END);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction q = {.sa_handler = request_quit}; sigaction(SIGTERM, &q, NULL); sigaction(SIGINT, &q, NULL); sigaction(SIGHUP, &q, NULL);
    unlink(CONTROL_PATH);
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX}; snprintf(address.sun_path, sizeof(address.sun_path), "%s", CONTROL_PATH);
    mode_t mask = umask(077);
    if (server < 0 || bind(server, (struct sockaddr*)&address, sizeof(address)) || listen(server, 8)) { say("FAIL control socket: %s", strerror(errno)); return 1; }
    umask(mask);
    if (chown(CONTROL_PATH, user_uid, user_gid)) {}   /* FAT32 cannot store it (the folder is the user's there anyway); requests are checked by SO_PEERCRED */
    say("android-session daemon: root %s, user %u, display %dx%d dpi %d, socket %s/%s, idle stop %d s", root, (unsigned)user_uid, display_w,
        display_h, display_dpi, user_xdg, user_display, idle_limit);
    write_entries(false);   /* the Android entry at least: Launchpad offers Android before its first boot */
    if (start) container_start();
    char wayland[256]; snprintf(wayland, sizeof(wayland), "%s/%s", user_xdg, user_display);
    while (!quit_requested) {
        struct pollfd p[2] = {{server, POLLIN, 0}, {watcher, POLLIN, 0}};
        int ready = poll(p, watcher >= 0 ? 2 : 1, (booted && apps_synced) || keeper <= 0 ? 2000 : 500);
        if (ready > 0 && (p[0].revents & POLLIN)) {
            int client = accept4(server, NULL, NULL, SOCK_CLOEXEC);
            if (client >= 0 && !handle_client(client)) close(client);
        }
        if (ready > 0 && watcher >= 0 && watcher == p[1].fd && p[1].revents) watcher_read();
        if (keeper > 0) {
            int status;
            if (waitpid(keeper, &status, WNOHANG) == keeper) { say("Android ended (status 0x%x)", status); keeper = 0; booted = apps_synced = false; ab_platform_handle = 0; drop_pending_installs(); }
        }
        if (kmsg >= 0) forward_kmsg(kmsg);
        boot_progress(); first_app_list(); launch_pending();
        if (keeper > 0 && !booted && now() - keeper_started > BOOT_LIMIT) { say("Android did not finish booting"); container_stop(); }
        if (now() - last_check >= 5) {
            last_check = now(); log_trim();
            if (stat(wayland, &st)) { say("desktop session ended"); break; }   /* logout: Aurora's socket went */
            if (apps_synced) { long long stamp = icons_mtime(); if (stamp != icons_stamp) { icons_stamp = stamp; sync_apps(); } }
            if (shown_windows > 0) last_used = now();
            idle_check();
        }
        publish_state();
    }
    container_stop();
    watcher_drop();
    unlink(CONTROL_PATH);
    say("android-session daemon exits");
    return 0;
}

/* ---- clients ---- */
static int connect_control(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (fd < 0) return -1;
    struct sockaddr_un address = {.sun_family = AF_UNIX}; snprintf(address.sun_path, sizeof(address.sun_path), "%s", CONTROL_PATH);
    if (connect(fd, (struct sockaddr*)&address, sizeof(address))) { close(fd); return -1; }
    return fd;
}
static void notify_desktop(const char* summary, const char* body) { notify_at(getenv("XDG_RUNTIME_DIR"), summary, body); }
static int client_main(int argc, char** argv) {
    gid_t gid = getgid(); uid_t uid = getuid();   /* a client needs no privilege: drop the set-user-ID one at once */
    if (setgid(gid) || setuid(uid) || (uid && !setuid(0))) { fprintf(stderr, "android-session: cannot drop privileges\n"); return 1; }
    const char* verb = argv[1]; const char* arg = argc > 2 ? argv[2] : "";
    int apk = -1;
    if (!strcmp(verb, "install")) {
        apk = open(arg, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
        if (apk < 0) { fprintf(stderr, "android-session: %s: %s\n", arg, strerror(errno)); return 1; }
        const char* base = strrchr(arg, '/'); arg = base ? base + 1 : arg;
    }
    int fd = connect_control();
    if (fd < 0 && strcmp(verb, "status") && strcmp(verb, "stop") && strcmp(verb, "quit") && strcmp(verb, "idle")) {   /* no daemon: start one (it is this program again) */
        pid_t pid = fork();
        if (pid == 0) {
            setsid(); int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); }
            char self[256]; ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1); if (n <= 0) _exit(127); self[n] = 0;
            execl(self, "android-session", "daemon", (char*)NULL); _exit(127);
        }
        for (int i = 0; i < 50 && fd < 0; i++) { usleep(100000); fd = connect_control(); }
    }
    if (fd < 0) { printf("stopped\n"); return strcmp(verb, "status") ? 2 : 0; }
    char line[600]; int n = snprintf(line, sizeof(line), "%s %s\n", verb, arg);
    char control[CMSG_SPACE(sizeof(int))]; memset(control, 0, sizeof(control));
    struct iovec iov = {line, (size_t)n};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
    if (apk >= 0) {
        message.msg_control = control; message.msg_controllen = sizeof(control);
        struct cmsghdr* c = CMSG_FIRSTHDR(&message); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &apk, sizeof(int));
    }
    if (sendmsg(fd, &message, MSG_NOSIGNAL) != n) { fprintf(stderr, "android-session: request failed\n"); return 1; }
    char answer[16384]; ssize_t got, total = 0;
    while ((got = read(fd, answer + total, sizeof(answer) - 1 - (size_t)total)) > 0) total += got;
    answer[total] = 0; fputs(answer, stdout);
    if (!strncmp(answer, "ok starting", 11) && (!strcmp(verb, "launch") || !strcmp(verb, "fullui"))) notify_desktop("Starting Android", "The app opens when Android is ready.");
    if (!strcmp(verb, "install")) {
        char body[300]; snprintf(body, sizeof(body), "%.200s%s", arg, !strncmp(answer, "ok installing when", 18) ? " installs when Android is ready." : !strncmp(answer, "ok", 2) ? " is being installed." : " could not be installed.");
        notify_desktop(!strncmp(answer, "ok", 2) ? "Installing app" : "App not installed", body);
    }
    return !strncmp(answer, "ok", 2) ? 0 : 1;
}
static int session_command(int argc, char** argv) {
    if (!strcmp(argv[1], "daemon")) return daemon_main(argc, argv);
    static const char* const verbs[] = {"launch", "fullui", "apps", "status", "start", "stop", "quit", "install", "uninstall", "idle"};
    for (unsigned i = 0; i < sizeof(verbs) / sizeof(*verbs); i++) if (!strcmp(argv[1], verbs[i])) return client_main(argc, argv);
    fprintf(stderr, "usage: android-session daemon [--start] [--size WxH] [--density DPI] [--idle-stop SECONDS] | launch PACKAGE | fullui | apps | "
                    "status | start | stop | quit | install FILE.apk | uninstall PACKAGE | idle SECONDS\n");
    return 2;
}
#endif
