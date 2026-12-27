/* The Steam client on the Aurora desktop (shared by the compositor's launcher, aurora_wineapps.c, and Files,
 * aurora_files.c).
 *
 * Its windows are painted by other processes than the one that owns them (a built-in Chromium). Wine 10's Wayland
 * driver cannot do that (WineHQ bug 56014): the windows stay black. Through Wine's X11 driver and Aurora's rootless
 * Xwayland they are drawn. A Wine session has ONE display driver - that of its first program - so the client must be
 * the first Windows program of the session, and what it starts runs through X11 too. It also needs -no-cef-sandbox
 * (Chromium's sandbox does not start under Wine) and -cef-disable-gpu (its pages are composited in software; the X11
 * path has no OpenGL here). */
#ifndef NEXUS_AURORA_STEAM_H
#define NEXUS_AURORA_STEAM_H
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "aurora_conf.h"

#define STEAM_OPTION_1 "-no-cef-sandbox"
#define STEAM_OPTION_2 "-cef-disable-gpu"

static inline bool steam_file_exists(const char* folder, const char* name) {
    char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/%s", folder, name); return !access(path, F_OK);
}
/* `folder` holds an installed Steam client: its program is written to `exe`. Right after SteamSetup.exe the folder
 * holds only the bootstrapper (Steam.exe, bin/, public/, uninstall.exe): the client is downloaded at its first start,
 * which must already go through X11 - the bootstrapper starts the client with the environment it got. */
static inline bool steam_folder(const char* folder, char* exe, size_t size) {
    static const char* const names[] = {"steam.exe", "Steam.exe"};
    if (!folder || !folder[0]) return false;
    if (!steam_file_exists(folder, "steamclient.dll") && !steam_file_exists(folder, "steamui.dll") && !steam_file_exists(folder, "package") &&
        !(steam_file_exists(folder, "uninstall.exe") && steam_file_exists(folder, "public"))) return false;
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++)
        if (steam_file_exists(folder, names[i])) { snprintf(exe, size, "%s/%s", folder, names[i]); return true; }
    return false;
}
/* `path` names the program of an installed Steam client (.../steam.exe beside the client's files). */
static inline bool steam_program(const char* path) {
    char folder[PATH_MAX], exe[PATH_MAX]; if (snprintf(folder, sizeof(folder), "%s", path) >= (int)sizeof(folder)) return false;
    char* end = strrchr(folder, '/'); if (!end || end == folder || strcasecmp(end + 1, "steam.exe")) return false;
    *end = 0; return steam_folder(folder, exe, sizeof(exe));
}
/* What runs of Wine now: 0 nothing, 1 only a session that is ending (the server and its services), 2 programs.
 * *steam: the Steam client is among them. */
static inline int steam_wine_session(bool* steam) {
    static const char* const services[] = {"wineserver", "services.exe", "winedevice.exe", "plugplay.exe", "svchost.exe", "rpcss.exe", "explorer.exe",
                                           "conhost.exe", "wineboot.exe", "start.exe", "tabtip.exe", "winemenubuilder"};
    int state = 0; *steam = false;
    DIR* d = opendir("/proc"); if (!d) return 0;
    for (struct dirent* e; (e = readdir(d));) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char path[64], comm[32] = ""; snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1); close(fd); if (n <= 0) continue;
        comm[n] = 0; if (comm[n - 1] == '\n') comm[--n] = 0;
        bool service = false;
        for (unsigned i = 0; i < sizeof(services) / sizeof(*services); i++) if (!strncmp(comm, services[i], 15)) service = true;
        if (service) { if (state < 1) state = 1; continue; }
        if (!strcasecmp(comm, "steam.exe") || !strncasecmp(comm, "steamwebhelper", 14)) { *steam = true; state = 2; }
        else if (n > 4 && !strcasecmp(comm + n - 4, ".exe")) state = 2;
    }
    closedir(d); return state;
}
/* DISPLAY and XAUTHORITY of Aurora's rootless X11 ($XDG_RUNTIME_DIR/aurora-x11.env, written by aurora_xwm.c) into the
 * environment. `apply` false: only say whether there is such a display. */
static inline bool steam_x11_env(bool apply) {
    const char* runtime = getenv("XDG_RUNTIME_DIR"); if (!runtime || runtime[0] != '/') runtime = "/run/user/1000";
    char path[PATH_MAX], line[256]; snprintf(path, sizeof(path), "%s/aurora-x11.env", runtime);
    FILE* f = aurora_conf_read(path); if (!f) return false;
    bool display = false;
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line); while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        char* value = strchr(line, '='); if (!value) continue;
        *value++ = 0;
        if (strcmp(line, "DISPLAY") && strcmp(line, "XAUTHORITY")) continue;
        if (!strcmp(line, "DISPLAY") && value[0]) display = true;
        if (apply) setenv(line, value, 1);
    }
    fclose(f); return display;
}
/* 0: the client may start (*session as steam_wine_session); -EBUSY: other Windows programs run, in a session it
 * cannot join; -ENOTSUP: the desktop has no X11 display. */
static inline int steam_start_allowed(int* session) {
    bool steam; *session = steam_wine_session(&steam);
    if (!steam_x11_env(false)) return -95;   /* ENOTSUP */
    return *session == 2 && !steam ? -16 : 0;   /* EBUSY */
}
/* In the forked child, before Wine is run: Wine's X11 driver, and no ending session of the other driver left. */
static inline void steam_child_setup(int session) {
    steam_x11_env(true);
    bool steam; for (int tenths = 0; session == 1 && tenths < 80 && steam_wine_session(&steam); tenths++) usleep(100000);
}
#define STEAM_BUSY_TEXT "Close the other Windows programs first: Steam has to be the first one that starts."
#define STEAM_NO_X11_TEXT "Steam needs the desktop's X11 support: Xwayland is not installed (wine_install.py --only xwayland) or it is off (~/.aurora/x11.conf)."
#endif
