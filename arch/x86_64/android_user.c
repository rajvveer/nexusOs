/* Android container launcher: what Waydroid's LXC setup does before it starts Android's /init (tests/test_x64_android.py).
 *
 *   android64 [ROOT [SECONDS]]          default /android (a Waydroid system image with the vendor image at /vendor), 600 s
 *   (or /nexus/android.conf: "ROOT SECONDS")
 *
 * 1. The directories LXC covers with tmpfs (dev, mnt, tmp, var, run, ...) are emptied: inside a container root the
 *    kernel's tmpfs mount is the directory itself (mount.c), so a fresh start needs empty ones.
 * 2. /dev gets Waydroid's nodes (config_nodes: null, zero, tty, binder, hwbinder, vndbinder, tun) as character special
 *    files; the kernel opens its own device for such a node (device.c device_char_path).
 * 3. proc, sysfs (read-only) and devpts are mounted below ROOT (kernel aliases of /proc, /sys, /dev/pts).
 * 4. A child in a new PID namespace chroots to ROOT and executes /init (Waydroid's init skips SELinux and the mounts
 *    above) as PID 1 of the container.
 * 5. Until the deadline the launcher forwards the container's /dev/kmsg records (init and its services log there) to
 *    the console as "[and] ..." lines and reports the container's processes whenever they change ("[and] PS ...").
 *    At the end it runs getprop (init.svc.* states) and logcat -d inside the container, prints a summary and stops
 *    the container.
 * Timed actions (tests; more lines of /nexus/android.conf, "at SECONDS ACTION ARGS", seconds after init started):
 *    launch PKG         as `waydroid app launch`: waydroid.active_apps = PKG, IPlatform.launchApp, immersive policy
 *    fullui             as `waydroid show-full-ui`: waydroid.active_apps = Waydroid
 *    apps               IPlatform.getAppsInfo, one "[and] APP" line per app
 *    setprop KEY VALUE  IPlatform.setprop
 * An action waits (until the deadline) for WayDroidService's "waydroidplatform" to be registered. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "android_binder.h"

static char root[256] = "/android";
static unsigned seconds = 600;

static void say(const char* format, ...) {
    char text[1200]; va_list list; va_start(list, format); vsnprintf(text, sizeof(text), format, list); va_end(list);
    printf("[and] %s\n", text); fflush(stdout);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void at(char* out, size_t size, const char* relative) { snprintf(out, size, "%s/%s", root, relative); }

static int remove_entry(const char* path, const struct stat* st, int type, struct FTW* ftw) {
    (void)st; (void)type;
    if (ftw->level == 0) return 0;   /* keep the directory itself */
    if (remove(path) && errno != ENOENT) say("cannot remove %s: %s", path, strerror(errno));
    return 0;
}
static void empty_directory(const char* relative, mode_t mode, uid_t uid, gid_t gid) {
    char path[512]; at(path, sizeof(path), relative);
    struct stat st;
    if (stat(path, &st)) { if (mkdir(path, mode)) { say("mkdir %s: %s", path, strerror(errno)); return; } }
    else nftw(path, remove_entry, 32, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);   /* not into another file system: dev/pts of an earlier start is the kernel's /dev/pts */
    if (chmod(path, mode) || chown(path, uid, gid)) say("chmod/chown %s: %s", path, strerror(errno));
}
static void node(const char* relative, mode_t mode, unsigned major, unsigned minor) {
    char path[512]; at(path, sizeof(path), relative);
    if (mknod(path, S_IFCHR | mode, makedev(major, minor))) say("mknod %s: %s", path, strerror(errno));
    else chmod(path, mode);
}
static void pseudo(const char* type, const char* relative, unsigned long flags) {
    char path[512]; at(path, sizeof(path), relative);
    if (mount(type, path, type, flags, NULL)) say("mount %s on %s: %s", type, path, strerror(errno));
}

/* ---- the container's processes ---- */
static bool in_container(int pid) {
    char link[64], target[512]; snprintf(link, sizeof(link), "/proc/%d/root", pid);
    ssize_t n = readlink(link, target, sizeof(target) - 1); if (n <= 0) return false; target[n] = 0;
    return !strcmp(target, root);
}
static void process_name(int pid, char* out, size_t size) {
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC); out[0] = 0; if (fd < 0) return;
    ssize_t n = read(fd, out, size - 1); close(fd); if (n <= 0) { out[0] = 0; return; } out[n] = 0;
    const char* base = strrchr(out, '/'); if (base) memmove(out, base + 1, strlen(base + 1) + 1);
}
static char last_list[8192];
static unsigned report_processes(bool force) {
    char list[8192] = ""; unsigned count = 0;
    DIR* d = opendir("/proc"); if (!d) return 0;
    for (struct dirent* e; (e = readdir(d));) {
        int pid = atoi(e->d_name); if (pid <= 0 || !in_container(pid)) continue;
        char name[256]; process_name(pid, name, sizeof(name)); if (!name[0]) continue;
        if (strlen(list) + strlen(name) + 2 < sizeof(list)) { strcat(list, " "); strcat(list, name); }
        count++;
    }
    closedir(d);
    if (force || strcmp(list, last_list)) { say("PS %u:%s", count, list); strcpy(last_list, list); }
    return count;
}
static bool running(const char* name) {
    char needle[128]; snprintf(needle, sizeof(needle), " %s", name);
    for (const char* p = last_list; (p = strstr(p, needle)); p += strlen(needle)) if (!p[strlen(needle)] || p[strlen(needle)] == ' ') return true;
    return false;
}

/* ---- /dev/kmsg: records written by user space (facility != kernel) ---- */
static void forward_kmsg(int fd) {
    char record[2048];
    for (;;) {
        ssize_t n = read(fd, record, sizeof(record) - 1);
        if (n < 0 && errno == EPIPE) continue;
        if (n <= 0) return;
        record[n] = 0; if (record[n - 1] == '\n') record[n - 1] = 0;
        unsigned prio = (unsigned)atoi(record); if (!(prio >> 3)) continue;   /* the kernel's own lines are on the serial log already */
        const char* text = strchr(record, ';'); text = text ? text + 1 : record;
        say("%s", text);
    }
}

/* ---- a program inside the container (its root; the launcher's PID namespace) ---- */
static char* const android_env[] = {"PATH=/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:/system_ext/bin:/system/bin:/system/xbin:/odm/bin:/vendor/bin:/vendor/xbin",
    "ANDROID_ROOT=/system", "ANDROID_DATA=/data", "ANDROID_STORAGE=/storage", "ANDROID_ART_ROOT=/apex/com.android.art",
    "ANDROID_I18N_ROOT=/apex/com.android.i18n", "ANDROID_TZDATA_ROOT=/apex/com.android.tzdata", "ANDROID_RUNTIME_ROOT=/apex/com.android.runtime", NULL};
/* android_env plus what Android 13's derive_classpath wrote at boot (init's load_exports: "export NAME VALUE" lines):
 * BOOTCLASSPATH, DEX2OATBOOTCLASSPATH and SYSTEMSERVERCLASSPATH, which app_process needs. Inside the root. */
static char** inside_env(void) {
    static char* env[24]; static char text[16384]; unsigned n = 0;
    for (; android_env[n]; n++) env[n] = android_env[n];
    int fd = open("/data/system/environ/classpath", O_RDONLY | O_CLOEXEC);
    ssize_t got = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;
    if (fd >= 0) close(fd);
    if (got > 0) text[got] = 0;
    for (char* line = got > 0 ? text : NULL; line && n + 1 < sizeof(env) / sizeof(*env);) {
        char* end = strchr(line, '\n'); if (end) *end = 0;
        char* space = strncmp(line, "export ", 7) ? NULL : strchr(line + 7, ' ');
        if (space) { *space = '='; env[n++] = line + 7; }
        line = end ? end + 1 : NULL;
    }
    env[n] = NULL; return env;
}
/* uid 0: as root; otherwise as that Android uid (2000 = shell, as `adb shell`: its commands act for com.android.shell) */
static void run_inside_as(const char* label, char* const argv[], const char* filter, unsigned limit, double timeout, uid_t uid) {
    int out[2]; if (pipe2(out, O_CLOEXEC)) return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out[1], 1); dup2(out[1], 2);
        int null = open("/dev/null", O_RDONLY); if (null >= 0) dup2(null, 0);
        if (chroot(root) || chdir("/")) _exit(126);
        char** env = inside_env();   /* as root: /data/system/environ is system's */
        if (uid) {
            gid_t groups[] = {1004, 1007, 1011, 1015, 1028, 3001, 3002, 3003, 3006};   /* input log adb sdcard_rw sdcard_r net_bt* inet net_bw_stats */
            if (setgroups(sizeof(groups) / sizeof(groups[0]), groups) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid)) _exit(125);
        }
        execve(argv[0], argv, env); _exit(127);
    }
    close(out[1]);
    if (pid < 0) { close(out[0]); return; }
    say("RUN %s", label);
    FILE* f = fdopen(out[0], "r"); char line[1024]; unsigned shown = 0, total = 0; double end = now() + timeout;
    struct pollfd p = {out[0], POLLIN, 0};
    while (now() < end) {
        if (poll(&p, 1, 500) <= 0) { if (waitpid(pid, NULL, WNOHANG) == pid) { pid = 0; break; } continue; }
        if (!fgets(line, sizeof(line), f)) break;
        line[strcspn(line, "\n")] = 0; total++;
        if ((!filter || strstr(line, filter)) && shown < limit) { say("%s| %s", label, line); shown++; }
    }
    int status = 0;
    if (pid > 0) { if (waitpid(pid, &status, WNOHANG) != pid) { kill(pid, SIGKILL); waitpid(pid, &status, 0); say("%s: timed out", label); } }
    fclose(f);
    say("%s: %u lines (%u shown), status 0x%x", label, total, shown, status);
}
static void run_inside(const char* label, char* const argv[], const char* filter, unsigned limit, double timeout) {
    run_inside_as(label, argv, filter, limit, timeout, 0);
}

/* a continuous logcat (once logd listens and bionic's APEX is mounted): the services' own logs, which never reach kmsg */
static int logcat_fd = -1; static pid_t logcat_pid; static unsigned logcat_lines; static char logcat_partial[2048]; static size_t logcat_have;
static void logcat_start(void) {
    char socket_path[512], libc_path[512]; struct stat st;
    at(socket_path, sizeof(socket_path), "dev/socket/logdr"); at(libc_path, sizeof(libc_path), "apex/com.android.runtime/lib64/bionic/libc.so");
    if (stat(socket_path, &st) || stat(libc_path, &st)) return;
    int out[2]; if (pipe2(out, O_CLOEXEC)) return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out[1], 1); dup2(out[1], 2);
        if (chroot(root) || chdir("/")) _exit(126);
        char* const argv[] = {"/system/bin/logcat", "-v", "brief", "-b", "main,system,crash,events", NULL};
        execve(argv[0], argv, android_env); _exit(127);
    }
    close(out[1]);
    if (pid < 0) { close(out[0]); return; }
    fcntl(out[0], F_SETFL, O_NONBLOCK); logcat_fd = out[0]; logcat_pid = pid; say("logcat streaming (pid %d)", pid);
}
static void logcat_forward(void) {
    if (logcat_fd < 0) return;
    for (;;) {
        ssize_t n = read(logcat_fd, logcat_partial + logcat_have, sizeof(logcat_partial) - 1 - logcat_have);
        if (n == 0) { say("logcat ended after %u lines", logcat_lines); close(logcat_fd); logcat_fd = -1; waitpid(logcat_pid, NULL, WNOHANG); return; }
        if (n < 0) return;
        logcat_have += (size_t)n; logcat_partial[logcat_have] = 0;
        char* line = logcat_partial; char* end;
        while ((end = strchr(line, '\n'))) { *end = 0; if (*line && logcat_lines++ < 250000) say("L| %s", line); line = end + 1; }
        logcat_have = strlen(line); memmove(logcat_partial, line, logcat_have + 1);
        if (logcat_have == sizeof(logcat_partial) - 1) { say("L| %s", logcat_partial); logcat_have = 0; }
    }
}

/* ---- timed actions (tests) ---- */
struct action { double at; char verb[16], a[160], b[160]; bool done; };
static struct action actions[32]; static unsigned action_count;
static void print_app(const struct ab_app* app, void* data) {
    (void)data; say("APP %s|%s|%s|%s", app->name, app->package, app->component, app->launcher ? "launcher" : "-");
}
static void run_actions(double elapsed) {
    for (unsigned i = 0; i < action_count; i++) {
        struct action* x = &actions[i];
        if (x->done || elapsed < x->at) continue;
        if (!ab_platform()) {   /* not up yet: later */
            static double noted; if (elapsed - noted >= 20) { noted = elapsed; say("binder: waydroidplatform unavailable (%s)", ab_error); }
            return;
        }
        x->done = true; int status = 0;
        if (!strcmp(x->verb, "launch")) {
            status = ab_setprop("waydroid.active_apps", x->a);
            if (!status) status = ab_launch(x->a);
            char multi[16] = "false"; ab_getprop("persist.waydroid.multi_windows", "false", multi, sizeof(multi));
            int policy = ab_settings_put_string(2, "policy_control", !strcmp(multi, "true") ? "immersive.full=*" : "immersive.status=*");
            say("ACTION launch %s: %d (multi_windows=%s, policy %d)", x->a, status, multi, policy);
        } else if (!strcmp(x->verb, "fullui")) {
            status = ab_setprop("waydroid.active_apps", "Waydroid");
            if (!status) status = ab_settings_put_string(2, "policy_control", "null*");
            say("ACTION fullui: %d", status);
        } else if (!strcmp(x->verb, "apps")) {
            status = ab_apps(print_app, NULL); say("ACTION apps: %d", status);
        } else if (!strcmp(x->verb, "setprop")) {
            status = ab_setprop(x->a, x->b); say("ACTION setprop %s=%s: %d", x->a, x->b, status);
        } else if (!strcmp(x->verb, "notify")) {   /* a notification from the shell: its default sound plays (tests: audio) */
            /* Do Not Disturb off first: the night "Sleeping" schedule would silence it (Android's clock may be UTC here) */
            char* const dnd[] = {"/system/bin/cmd", "notification", "set_dnd", "off", NULL};
            run_inside("dnd", dnd, NULL, 10, 30);
            char* const argv[] = {"/system/bin/cmd", "notification", "post", "-S", "bigtext", "-t", "NexusOS", "nexus", "Android sound through NexusOS", NULL};
            run_inside_as("notify", argv, NULL, 10, 30, 2000); say("ACTION notify");
        } else if (!strcmp(x->verb, "tone")) {   /* tests/android_tone: a 440 Hz AudioTrack as the shell user (tests: audio) */
            char* const argv[] = {"/system/bin/sh", "-c", "CLASSPATH=/data/nexus/tone.dex exec app_process /system/bin Tone 3", NULL};
            run_inside_as("tone", argv, NULL, 20, 60, 2000); say("ACTION tone");
        } else if (!strcmp(x->verb, "alsa")) {   /* tests/android_alsa: Android's alsa-lib opening the HAL's PCMs (tests: audio) */
            char* const argv[] = {"/vendor/bin/alsaprobe", NULL};
            run_inside("alsa", argv, NULL, 60, 30); say("ACTION alsa");
        } else if (!strcmp(x->verb, "sh") && x->a[0] && !strchr(x->a, '/')) {   /* tests/android_scripts/NAME as root (diagnostics) */
            char script[200]; snprintf(script, sizeof(script), "/data/nexus/%s", x->a);
            char* const argv[] = {"/system/bin/sh", script, NULL};
            run_inside("sh", argv, NULL, 120, 30); say("ACTION sh %s", x->a);
        } else if (!strcmp(x->verb, "volmax")) {   /* android-session's boot step: media volume at its maximum */
            status = ab_stream_volume_max(3); say("ACTION volmax: %d%s%s", status, status ? " " : "", status ? ab_error : "");
        } else if (!strcmp(x->verb, "tz")) {   /* the daemon's time zone sync (IAlarmManager.setTimeZone) */
            char zone[64] = "";
            status = ab_set_timezone(x->a); ab_getprop("persist.sys.timezone", "", zone, sizeof(zone));
            say("ACTION tz %s: %d%s%s, persist.sys.timezone=%s", x->a, status, status ? " " : "", status ? ab_error : "", zone);
        } else say("ACTION unknown %s", x->verb);
    }
}

/* ---- the container: LXC's part (steps 1-3), then Android's /init as PID 1 of a new PID namespace (step 4) ----
 * xdg/display: the compositor's Wayland socket, handed to Waydroid's hwcomposer; open_socket: make it reachable for
 * any user (tests: Aurora runs as root there); probe: check the hand-over as Android's system user (diagnostics).
 * The caller's mount namespace becomes the container's. Returns init's pid (or -1). */
static pid_t container_setup(const char* xdg, const char* display, bool open_socket, bool probe) {
    struct stat st;
    /* 1. LXC's tmpfs mounts (Waydroid config_nodes: dev, tmp, var, run, mnt_extra; init's own: mnt, debug_ramdisk, ...) */
    empty_directory("dev", 0755, 0, 0);
    empty_directory("mnt", 0755, 0, 1000);
    empty_directory("tmp", 0755, 0, 0); empty_directory("var", 0755, 0, 0); empty_directory("run", 0755, 0, 0);
    empty_directory("mnt_extra", 0755, 0, 0); empty_directory("debug_ramdisk", 0755, 0, 0);
    empty_directory("second_stage_resources", 0755, 0, 0); empty_directory("apex", 0755, 0, 0); empty_directory("linkerconfig", 0755, 0, 0);
    /* 2. Waydroid's device nodes (init itself makes kmsg, random, urandom, ptmx) */
    node("dev/null", 0666, 1, 3); node("dev/zero", 0666, 1, 5); node("dev/tty", 0666, 5, 0);
    node("dev/binder", 0666, 10, 60); node("dev/hwbinder", 0666, 10, 61); node("dev/vndbinder", 0666, 10, 62);
    node("dev/tun", 0660, 10, 200);
    node("dev/fuse", 0666, 10, 229);   /* vold mounts /storage/emulated through FUSE (MediaProvider serves it; fuse.c) */
    /* sound: the kernel's ALSA card 0 (control, playback, capture), as Android's ueventd.rc owns them (system:audio
     * 0660); the audio HAL in audioserver opens them through alsa-lib (tests/android_image.py ASOUND_CONF) */
    { char path[512]; at(path, sizeof(path), "dev/snd"); mkdir(path, 0755); }
    static const struct { const char* name; unsigned minor; } snd[] = {{"dev/snd/controlC0", 0}, {"dev/snd/pcmC0D0p", 16}, {"dev/snd/pcmC0D0c", 24}};
    for (unsigned i = 0; i < sizeof(snd) / sizeof(*snd); i++) {
        char path[512]; at(path, sizeof(path), snd[i].name); unlink(path);
        node(snd[i].name, 0660, 116, snd[i].minor);
        if (chown(path, 1000, 1005)) say("chown %s: %s", path, strerror(errno));
    }
    { char path[512]; at(path, sizeof(path), "dev/pts"); mkdir(path, 0755); }
    /* /dev/input with no devices: Waydroid's hwcomposer (user system) makes it and its wl_{touch,keyboard,pointer,tablet}
     * _events FIFOs, which Waydroid's EventHub reads as input devices. LXC's /dev is a tmpfs of mode 1777, so it can;
     * here the directory is system's (without it: "Failed to open pipe to InputFlinger" and no touch, mouse or keys). */
    { char path[512]; at(path, sizeof(path), "dev/input"); mkdir(path, 0755); if (chown(path, 1000, 1000)) say("chown %s: %s", path, strerror(errno)); }
    /* The container's own mount namespace (as LXC): Android's bind mounts (apexd's /apex/<name>, init's) die with the
     * container. */
    if (unshare(CLONE_NEWNS)) say("unshare(CLONE_NEWNS): %s (mounts land in the host namespace)", strerror(errno));
    /* 3. LXC's lxc.mount.auto = proc sys:ro, and devpts (proc below, by init: its PID namespace's process numbers). Here
     * they are the kernel's aliases of /proc, /sys and /dev/pts (mount.c), which outlive the container: a later start
     * mounts them again (proc then shows its new PID namespace), and emptying dev/ must not follow dev/pts. */
    pseudo("sysfs", "sys", MS_RDONLY); pseudo("devpts", "dev/pts", 0);
    /* 4. /init as PID 1 of a new PID namespace (below) */
    /* Under a Wayland compositor (Aurora): its $XDG_RUNTIME_DIR at the container's /run/user/1000, where Waydroid's
     * hwcomposer looks (waydroid.xdg_runtime_dir). The hwcomposer runs as Android's system user (uid 1000), the
     * desktop user's uid (Waydroid's host user is that uid too). */
    if (xdg && display && *xdg == '/') {
        char host_socket[512], inside[512]; snprintf(host_socket, sizeof(host_socket), "%s/%s", xdg, display);
        at(inside, sizeof(inside), "run/user"); mkdir(inside, 0755);
        at(inside, sizeof(inside), "run/user/1000"); mkdir(inside, 0755); if (chown(inside, 1000, 1000)) {}   /* path walks check the covered directory too */
        if (stat(host_socket, &st)) say("no Wayland socket at %s: %s", host_socket, strerror(errno));
        else if ((open_socket && (chmod(host_socket, 0777) || chmod(xdg, 0755))) || mount(xdg, inside, NULL, MS_BIND, NULL))
            say("Wayland socket hand-over failed: %s", strerror(errno));
        else {
            say("Wayland socket %s at the container's /run/user/1000/%s", host_socket, display);
            pid_t check = probe ? fork() : -1;   /* what the hwcomposer will see: Android's system user inside the root */
            if (check == 0) {
                char path[256]; snprintf(path, sizeof(path), "/run/user/1000/%s", display);
                if (chroot(root) || chdir("/") || setgid(1000) || setuid(1000)) { say("probe setup: %s", strerror(errno)); _exit(1); }
                struct stat d, s; int ds = stat("/run/user/1000", &d); int de = errno; int ss = stat(path, &s); int se = errno;
                say("probe: dir %s mode %o uid %d, socket %s mode %o", ds ? strerror(de) : "ok", ds ? 0 : d.st_mode, ds ? -1 : (int)d.st_uid,
                    ss ? strerror(se) : "ok", ss ? 0 : s.st_mode);
                int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
                struct sockaddr_un address = {.sun_family = AF_UNIX}; snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
                if (connect(fd, (struct sockaddr*)&address, sizeof(address))) say("probe: connect %s as uid 1000: %s", path, strerror(errno));
                else say("probe: connect %s as uid 1000: ok", path);
                _exit(0);
            }
            if (check > 0) waitpid(check, NULL, 0);
        }
    }
    /* the first fork after this is the namespace's PID 1: init (the probe above must come before) */
    if (unshare(CLONE_NEWPID)) say("unshare(CLONE_NEWPID): %s (init will not be PID 1)", strerror(errno));
    pid_t init = fork();
    if (init == 0) {
        pseudo("proc", "proc", 0);   /* as lxc-start mounts it: in the container's PID namespace, so /proc/1 is init */
        if (chroot(root) || chdir("/")) { printf("[and] FAIL chroot %s: %s\n", root, strerror(errno)); _exit(126); }
        char* const args[] = {"/init", NULL};
        char* const env[] = {"container=lxc", NULL};   /* as LXC passes it */
        /* NexusOS network shadow: Android shares the host's network (Waydroid's veth bridge is not needed), and the
         * configuration netd and IpClient apply (addresses, routes, rules, sysctls) changes only Android's view, so
         * starting or stopping Android never takes NexusOS offline. Inherited by every Android process. */
        if (prctl(0x4E585302 /* PR_NEXUS_NET_SHADOW */, 1, 0, 0, 0) != 1) printf("[and] network shadow unavailable: %s\n", strerror(errno));
        execve("/init", args, env);
        printf("[and] FAIL exec /init: %s\n", strerror(errno)); _exit(127);
    }
    if (init < 0) say("FAIL fork: %s", strerror(errno)); else say("init started (pid %d)", init);
    return init;
}

/* tests: the host's own network as NexusOS sees it (this launcher is not in the network shadow) */
static void report_host_network(const char* when) {
    char address[32] = "none"; int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq r; memset(&r, 0, sizeof(r)); snprintf(r.ifr_name, sizeof(r.ifr_name), "eth0");
    if (fd >= 0 && !ioctl(fd, SIOCGIFADDR, &r)) inet_ntop(AF_INET, &((struct sockaddr_in*)(void*)&r.ifr_addr)->sin_addr, address, sizeof(address));
    if (fd >= 0) close(fd);
    bool route = false; FILE* f = fopen("/proc/net/route", "r"); char line[256];
    while (f && fgets(line, sizeof(line), f)) { char name[32]; unsigned destination; if (sscanf(line, "%31s %x", name, &destination) == 2 && !destination) route = true; }
    if (f) fclose(f);
    say("host network %s: eth0 %s, default route %s", when, address, route ? "yes" : "no");
}
/* ---- tests: android64 [ROOT [SECONDS]] (the kernel's test-android runner) ---- */
static int test_main(int argc, char** argv) {
    FILE* conf = fopen("/nexus/android.conf", "r");
    if (conf) {
        char line[512], r[256]; unsigned s;
        if (fgets(line, sizeof(line), conf) && sscanf(line, "%255s %u", r, &s) == 2) { strcpy(root, r); seconds = s; }
        while (fgets(line, sizeof(line), conf) && action_count < sizeof(actions) / sizeof(*actions)) {
            struct action* x = &actions[action_count]; double t;
            x->a[0] = x->b[0] = 0;
            if (sscanf(line, "at %lf %15s %159s %159s", &t, x->verb, x->a, x->b) >= 2) { x->at = t; x->done = false; action_count++; }
        }
        fclose(conf);
    }
    if (argc > 1 && argv[1][0] == '/') {   /* the kernel's test runner passes a mode letter instead */
        snprintf(root, sizeof(root), "%s", argv[1]);
        if (argc > 2) seconds = (unsigned)atoi(argv[2]);
    }
    struct stat st; char init_path[512]; at(init_path, sizeof(init_path), "init");
    if (lstat(init_path, &st)) { say("FAIL no Android root at %s", root); return 2; }
    say("container root %s, %u s", root, seconds);
    int kmsg = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (kmsg < 0) say("cannot read /dev/kmsg: %s", strerror(errno)); else lseek(kmsg, 0, SEEK_END);
    /* the launcher shares the container's mount namespace, so the logcat and getprop it starts inside see /apex */
    double started = now();
    report_host_network("before Android");
    pid_t init = container_setup(getenv("XDG_RUNTIME_DIR"), getenv("WAYLAND_DISPLAY"), true, true);
    if (init < 0) return 3;

    /* 5. watch */
    int status = 0; bool alive = true; double last_ps = 0; unsigned peak = 0;
    while (now() - started < seconds) {
        struct pollfd p[2] = {{kmsg, POLLIN, 0}, {logcat_fd, POLLIN, 0}};
        poll(p, 2, 250);
        if (kmsg >= 0) forward_kmsg(kmsg);
        if (logcat_fd < 0 && !logcat_pid) logcat_start();
        logcat_forward();
        if (waitpid(init, &status, WNOHANG) == init) { alive = false; break; }
        if (action_count) run_actions(now() - started);
        if (now() - last_ps >= 3) { unsigned n = report_processes(false); if (n > peak) peak = n; last_ps = now(); }
    }
    if (kmsg >= 0) forward_kmsg(kmsg);
    logcat_forward();
    if (!alive) say("init EXITED after %.0f s: status 0x%x", now() - started, status);
    unsigned count = report_processes(true);
    if (alive) {
        char* const getprop[] = {"/system/bin/getprop", NULL};
        run_inside("getprop", getprop, "init.svc.", 200, 60);
        run_inside("getprop-boot", getprop, "boot", 40, 60);
        char* const logcat[] = {"/system/bin/logcat", "-d", "-b", "all", "-v", "brief", NULL};
        run_inside("logcat", logcat, NULL, logcat_lines ? 20 : 600, 120);
        char* const connectivity[] = {"/system/bin/dumpsys", "connectivity", NULL};   /* Android's networks: VALIDATED = internet */
        run_inside("connectivity", connectivity, "Transports:", 12, 60);
        /* shared storage: vold's FUSE mount of /mnt/user/0/emulated (MediaProvider) under /storage/emulated */
        char* const storage[] = {"/system/bin/sh", "-c", "grep -E ' /(mnt/user/0|storage)/emulated ' /proc/mounts; ls /storage/emulated/0", NULL};
        run_inside("storage", storage, NULL, 30, 60);
        if (kmsg >= 0) forward_kmsg(kmsg);
    }
    report_host_network("with Android running");
    say("SUMMARY init=%s processes=%u peak=%u servicemanager=%d logd=%d hwservicemanager=%d zygote=%d system_server=%d after %.0f s",
        alive ? "alive" : "exited", count, peak, running("servicemanager"), running("logd"), running("hwservicemanager"),
        running("zygote64") || running("zygote"), running("system_server"), now() - started);
    if (logcat_pid > 0) { kill(logcat_pid, SIGKILL); waitpid(logcat_pid, NULL, 0); }
    if (alive) { kill(init, SIGKILL); waitpid(init, &status, 0); }
    return 0;
}

#include "android_session.h"

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && argv[1][0] != '/' && argv[1][1]) return session_command(argc, argv);   /* android-session VERB ... */
    return test_main(argc, argv);
}
