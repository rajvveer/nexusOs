/* Windows programs on the Aurora desktop.
 *
 * Wine's winemenubuilder turns Start-menu shortcuts of installed programs into freedesktop entries
 * ($HOME/.local/share/applications/wine/Programs/.../NAME.desktop; file associations are wine-extension-EXT.desktop with
 * NoDisplay=true) and their icons into PNG files ($HOME/.local/share/icons/hicolor/<size>/apps/<Icon>.png).
 * wineapps_refresh() lists the visible entries after the fixed Aurora apps in the registry Spotlight and Launchpad
 * show, wineapps_launch() runs an entry (Exec unquoted per the Desktop Entry Specification, field codes dropped,
 * working folder from Path), and the icon hook draws the PNG (libpng is loaded on demand; without it, or without
 * the file, macui's generic icon is drawn). Also used by Files: wineapps_open_file() runs .exe/.msi/.lnk/.bat with
 * "wine start /unix FILE".
 * Android apps (android_user.c "android-session") are listed the same way: the session daemon keeps one entry per
 * launchable Android app in $HOME/.local/share/applications/android/<package>.desktop (Exec: android-session launch
 * <package>, Icon: the PNG Android saved in its /data/icons); their windows (app_id "waydroid.<package>") get the
 * same icon in the dock (wineapps_package_icon).
 * Installed applications: the visible entries of ~/.local/share/applications, /usr/local/share/applications,
 * /usr/share/applications and flatpak's exports follow (Terminal=true, OnlyShowIn without NexusOS, NotShowIn NexusOS, a
 * missing TryExec and the names of Aurora's own applications are left out); icons also from /usr/share/icons/hicolor and
 * /usr/share/pixmaps. They are logged as "AURORA DESKTOP ENTRIES count= names=" and get Aurora's X display
 * (aurora_xwm.c) besides WAYLAND_DISPLAY. In another user's session only the system-wide entries are listed, and the
 * session's agent starts them as that user (aurora_session_run). */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "aurora_wineapps.h"
#include "aurora_games.h"   /* a program of the games disk cannot start without the disk */
#include "aurora_steam.h"   /* the Steam client: Wine's X11 driver, its options, first program of the session */
#include "aurora_session.h"
#include "aurora_xwm.h"
#include "../../kernel/framebuffer.h"

struct wineapp { char name[64], exec[1024], path[512], icon[160], desktop[PATH_MAX], package[160]; int64_t mtime; uint32_t* pixels; int size; bool icon_tried, android, system, home; };   /* home: from the boot user's folder */
static bool scanning_system, scanning_home;   /* scan(): the installed applications' folders (filters in read_entry); below the boot user's home */
static const ui_app_t* fixed_apps; static int fixed_apps_count;
static struct wineapp apps[WINEAPPS_MAX];
static int app_count, scan_budget;   /* directory entries one refresh may still visit */
static bool scanning_android;       /* scan(): the Android entries (one folder, the package in the file name) */
static ui_app_t registry[64 + WINEAPPS_MAX];
static pid_t launchers[16];   /* running launcher processes (start.exe /exec waits for the program, see wineapps_reaped) */

/* ---- .desktop parsing ---- */
static void unescape_string(const char* in, char* out, size_t size) {
    size_t n = 0;
    for (; *in && n + 1 < size; in++) {
        if (*in == '\\' && in[1]) {
            char c = *++in; out[n++] = c == 's' ? ' ' : c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
        } else out[n++] = *in;
    }
    out[n] = 0;
}
/* A regular file of at most limit bytes, opened without blocking: a FIFO or a device (/dev/zero) behind a .desktop or
 * icon name must not stall the compositor. */
static FILE* open_regular(const char* file, off_t limit, struct stat* st) {
    int fd = open(file, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return NULL;
    FILE* f = !fstat(fd, st) && S_ISREG(st->st_mode) && st->st_size <= limit ? fdopen(fd, "r") : NULL;
    if (!f) close(fd);
    return f;
}
static bool read_entry(const char* file, struct wineapp* app) {
    struct stat st; FILE* f = open_regular(file, 65536, &st); if (!f) return false;
    char line[2048]; bool group = false, visible = true, application = false, terminal = false, shown = true; char tryexec[256] = ""; memset(app, 0, sizeof(*app));
    app->mtime = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
    while (ftell(f) <= 65536 && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line); while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (line[0] == '[') { group = !strcmp(line, "[Desktop Entry]"); continue; }
        if (!group || line[0] == '#') continue;
        char* eq = strchr(line, '='); if (!eq) continue;
        *eq = 0; const char* key = line; char* value = eq + 1;
        size_t k = strlen(key); while (k && key[k - 1] == ' ') line[--k] = 0;
        while (*value == ' ') value++;
        if (!strcmp(key, "Name")) unescape_string(value, app->name, sizeof(app->name));
        else if (!strcmp(key, "Exec")) unescape_string(value, app->exec, sizeof(app->exec));
        else if (!strcmp(key, "Path")) unescape_string(value, app->path, sizeof(app->path));
        else if (!strcmp(key, "Icon")) unescape_string(value, app->icon, sizeof(app->icon));
        else if (!strcmp(key, "Type")) application = !strcmp(value, "Application");
        else if ((!strcmp(key, "NoDisplay") || !strcmp(key, "Hidden")) && !strcmp(value, "true")) visible = false;
        else if (!strcmp(key, "Terminal")) terminal = !strcmp(value, "true");
        else if (!strcmp(key, "TryExec")) unescape_string(value, tryexec, sizeof(tryexec));
        else if (!strcmp(key, "OnlyShowIn")) shown = strstr(value, "NexusOS") != NULL;
        else if (!strcmp(key, "NotShowIn") && strstr(value, "NexusOS")) shown = false;
    }
    fclose(f);
    snprintf(app->desktop, sizeof(app->desktop), "%s", file);
    app->home = scanning_home;
    if (scanning_system) {   /* installed applications */
        app->system = true;
        if (terminal || !shown) return false;
        if (tryexec[0]) {
            if (tryexec[0] == '/') { if (access(tryexec, X_OK)) return false; }
            else { char path[PATH_MAX]; bool found = false; static const char* const bins[] = {"/usr/local/bin", "/usr/bin", "/bin", "/usr/games"};
                for (unsigned b = 0; b < sizeof(bins) / sizeof(*bins) && !found; b++) { snprintf(path, sizeof(path), "%s/%s", bins[b], tryexec); found = !access(path, X_OK); }
                if (!found) return false; }
        }
        for (int i = 0; i < fixed_apps_count; i++) if ((fixed_apps[i].name && !strcasecmp(fixed_apps[i].name, app->name)) || (fixed_apps[i].title && !strcasecmp(fixed_apps[i].title, app->name))) return false;   /* "Google Chrome" is the Dock's Chrome */
    }
    return application && visible && app->name[0] && app->exec[0];
}
static int compare_apps(const void* a, const void* b) { return strcasecmp(((const struct wineapp*)a)->name, ((const struct wineapp*)b)->name); }
/* The walk runs on the compositor thread: symlinked directories are not followed (a link to '.' or '/' would make it
 * endless) and one refresh visits at most 4096 entries. */
static void scan(const char* directory, int depth) {
    DIR* dir = opendir(directory); if (!dir) return;
    struct dirent* e;
    while (scan_budget >= 0 && (e = readdir(dir)) && app_count < WINEAPPS_MAX) {
        if (scan_budget-- == 0) { printf("[64] AURORA WINEAPPS SCAN LIMIT dir=%s\n", directory); fflush(stdout); break; }
        if (e->d_name[0] == '.') continue;
        char full[PATH_MAX]; if (snprintf(full, sizeof(full), "%s/%s", directory, e->d_name) >= (int)sizeof(full)) continue;
        struct stat st; if (lstat(full, &st)) continue;
        if (S_ISDIR(st.st_mode)) {   /* the user's own folder: its wine/ and android/ entries were read before */
            if (depth < 6 && !(scanning_system && scanning_home && !depth && (!strcmp(e->d_name, "wine") || !strcmp(e->d_name, "android")))) scan(full, depth + 1);
            continue;
        }
        size_t n = strlen(e->d_name);
        if (n < 9 || strcmp(e->d_name + n - 8, ".desktop")) continue;
        struct wineapp candidate;
        if (!read_entry(full, &candidate)) continue;   /* only a regular file (also behind a symlink) */
        if (scanning_android) { candidate.android = true; snprintf(candidate.package, sizeof(candidate.package), "%.*s", (int)(n - 8), e->d_name); }
        bool duplicate = false;
        for (int i = 0; i < app_count; i++) if (!strcmp(apps[i].name, candidate.name) && !strcmp(apps[i].exec, candidate.exec)) duplicate = true;
        if (!duplicate) apps[app_count++] = candidate;
    }
    closedir(dir);
}
int wineapps_refresh(const ui_app_t* fixed, int fixed_count, int dock_count) {
    /* Decoded icons survive the rescan (each Spotlight/Launchpad open) while the entry (file, Icon, mtime) is unchanged. */
    struct wineapp* old = app_count ? malloc((size_t)app_count * sizeof(*old)) : NULL; int old_count = old ? app_count : 0;
    if (old) memcpy(old, apps, (size_t)old_count * sizeof(*old));
    else for (int i = 0; i < app_count; i++) free(apps[i].pixels);
    app_count = 0; scan_budget = 4096;
    const char* home = getenv("HOME"); char root[PATH_MAX];
    snprintf(root, sizeof(root), "%s/.local/share/applications/wine", home && home[0] ? home : "/home/nexus");
    bool own = !aurora_session_foreign();   /* another user's session gets nothing out of the boot user's home folder */
    if (own) {
        scanning_home = true; scan(root, 0);
        snprintf(root, sizeof(root), "%s/.local/share/applications/android", home && home[0] ? home : "/home/nexus");
        scanning_android = true; scan(root, 6); scanning_android = false;   /* depth 6: that folder only */
    }
    fixed_apps = fixed; fixed_apps_count = fixed_count; scanning_system = true;   /* installed applications: the user's own entries first */
    if (own) { snprintf(root, sizeof(root), "%s/.local/share/applications", home && home[0] ? home : "/home/nexus"); scan(root, 0); }
    scanning_home = false;
    static const char* const roots[] = {"/usr/local/share/applications", "/usr/share/applications", "/var/lib/flatpak/exports/share/applications"};
    for (unsigned r = 0; r < sizeof(roots) / sizeof(*roots); r++) scan(roots[r], 2);
    scanning_system = false;
    qsort(apps, (size_t)app_count, sizeof(apps[0]), compare_apps);
    for (int i = 0; i < app_count; i++) for (int k = 0; k < old_count; k++)
        if (old[k].pixels && old[k].mtime == apps[i].mtime && !strcmp(old[k].desktop, apps[i].desktop) && !strcmp(old[k].icon, apps[i].icon)) {
            apps[i].pixels = old[k].pixels; apps[i].size = old[k].size; apps[i].icon_tried = true; old[k].pixels = NULL; break;
        }
    for (int k = 0; k < old_count; k++) free(old[k].pixels);
    free(old);
    int n = 0;
    for (int i = 0; i < fixed_count && n < (int)(sizeof(registry) / sizeof(*registry)); i++) registry[n++] = fixed[i];
    for (int i = 0; i < app_count && n < (int)(sizeof(registry) / sizeof(*registry)); i++)
        registry[n++] = (ui_app_t){apps[i].name, WINEAPPS_ACTION_BASE + i, WINEAPPS_ICON_BASE + i, NULL};
    ui_set_apps(registry, n, dock_count);
    /* log the list when it changes (tests and diagnostics) */
    static char last[1024], last_system[2048]; char names[1024] = "", system_names[2048] = ""; size_t used = 0, used_system = 0; int wine = 0, system = 0;
    for (int i = 0; i < app_count; i++) {
        if (apps[i].system) { if (used_system + 2 < sizeof(system_names)) used_system += (size_t)snprintf(system_names + used_system, sizeof(system_names) - used_system, "%s%s", system++ ? "|" : "", apps[i].name); }
        else if (used + 2 < sizeof(names)) used += (size_t)snprintf(names + used, sizeof(names) - used, "%s%s", wine++ ? "|" : "", apps[i].name);
    }
    if (strcmp(names, last)) { strcpy(last, names); printf("[64] AURORA WINEAPPS count=%d names=%s\n", wine, names); fflush(stdout); }
    if (strcmp(system_names, last_system)) { strcpy(last_system, system_names); printf("[64] AURORA DESKTOP ENTRIES count=%d names=%s\n", system, system_names); fflush(stdout); }
    return app_count;
}
const char* wineapps_name(int action) {
    int i = action - WINEAPPS_ACTION_BASE; return i >= 0 && i < app_count ? apps[i].name : NULL;
}
bool wineapps_is_android(int action) {
    int i = action - WINEAPPS_ACTION_BASE; return i >= 0 && i < app_count && apps[i].android;
}
bool wineapps_system(int action) {
    int i = action - WINEAPPS_ACTION_BASE; return i >= 0 && i < app_count && apps[i].system;
}
/* Exec tokenizer: shell-like quoting (backslash outside quotes; \" \` \$ \\ inside double quotes); field codes removed. */
static int split_exec(const char* exec, char* storage, size_t size, char** argv, int max) {
    int argc = 0; size_t used = 0; const char* p = exec;
    while (*p && argc + 1 < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char* arg = storage + used; size_t n = 0; char quote = 0; bool field_only = false;
        while (*p && (quote || (*p != ' ' && *p != '\t'))) {
            char c = *p++;
            if (quote) {
                if (c == '"') { quote = 0; continue; }
                if (c == '\\' && (*p == '"' || *p == '`' || *p == '$' || *p == '\\')) c = *p++;
            } else if (c == '"') { quote = '"'; continue; }
            else if (c == '\\' && *p) c = *p++;
            else if (c == '%' && *p) {
                char code = *p++;
                if (code == '%') c = '%';
                else { if (!n && (*p == ' ' || !*p)) field_only = true; continue; }   /* %f %F %u %U %i %c %k ... */
            }
            if (used + n + 2 >= size) return -1;
            arg[n++] = c;
        }
        if (field_only && !n) continue;
        arg[n] = 0; used += n + 1; argv[argc++] = arg;
    }
    argv[argc] = NULL; return argc;
}
/* A program started from the desktop writes to nothing (games round). Aurora's own output is the system
 * console - in a VM the serial log, where every character is a VM exit - and its children inherited it: a game that
 * prints a line per frame, or ALSA's "underrun occurred" lines under load, slowed the whole machine.
 * NEXUS_WINE_LOG=FILE in Aurora's environment keeps the output (appended), for looking at a program that fails. */
static void quiet_output(void) {
    const char* log = getenv("NEXUS_WINE_LOG");
    int fd = log && log[0] ? open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
    if (fd < 0) fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    dup2(fd, STDOUT_FILENO); dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO) close(fd);
}
/* An installed application in another user's session: its agent starts it as that user, by its full path. */
static int launch_foreign(const struct wineapp* app, char** argv) {
    char program[PATH_MAX]; int first = 0;
    if (app->home || !app->system) return -EPERM;
    while (argv[first] && argv[first][0] != '/' && strchr(argv[first], '=')) first++;   /* KEY=VALUE before the program */
    if (!argv[first]) return -EINVAL;
    if (argv[first][0] != '/') {
        static const char* const bins[] = {"/usr/local/bin", "/usr/bin", "/bin", "/usr/games"}; bool found = false;
        if (strchr(argv[first], '/')) return -ENOENT;
        for (unsigned b = 0; b < sizeof(bins) / sizeof(*bins) && !found; b++) { snprintf(program, sizeof(program), "%s/%s", bins[b], argv[first]); found = !access(program, X_OK); }
        if (!found) return -ENOENT;
        argv[first] = program;
    }
    pid_t pid = aurora_session_run(argv, app->name); return pid > 0 ? pid : -EIO;
}
int wineapps_launch(int action, char* name, unsigned name_size) {
    int i = action - WINEAPPS_ACTION_BASE;
    if (i < 0 || i >= app_count) return 0;
    if (name && name_size) snprintf(name, name_size, "%s", apps[i].name);
    char storage[2048]; char* argv[64];
    int argc = split_exec(apps[i].exec, storage, sizeof(storage), argv, 64);
    if (argc <= 0) return -EINVAL;
    if (aurora_session_foreign()) return launch_foreign(&apps[i], argv);
    /* The Steam client (aurora_steam.h): its program with its options instead of the shortcut, which takes none. */
    char steam_exe[PATH_MAX]; int session = 0;
    bool steam = strcasestr(apps[i].exec, "steam") && steam_folder(apps[i].path, steam_exe, sizeof(steam_exe));
    if (!steam && strcasestr(apps[i].exec, "steam.lnk")) {   /* a shortcut without a working folder: the client's usual place */
        const char* prefix = getenv("WINEPREFIX"); char folder[PATH_MAX]; const char* home = getenv("HOME");
        for (int k = 0; k < argc; k++) if (!strncmp(argv[k], "WINEPREFIX=", 11)) prefix = argv[k] + 11;
        if (prefix && prefix[0]) snprintf(folder, sizeof(folder), "%s/drive_c/Program Files (x86)/Steam", prefix);
        else snprintf(folder, sizeof(folder), "%s/.wine/drive_c/Program Files (x86)/Steam", home && home[0] == '/' ? home : "/home/nexus");
        steam = steam_folder(folder, steam_exe, sizeof(steam_exe));
    }
    if (steam) {
        int allowed = steam_start_allowed(&session); if (allowed) return allowed;
        int wine = -1;
        for (int k = 0; k < argc; k++) {   /* the program "wine" - not an env assignment such as WINEPREFIX=/games/wine */
            if (strchr(argv[k], '=')) continue;
            const char* base = strrchr(argv[k], '/'); if (!strcmp(base ? base + 1 : argv[k], "wine")) { wine = k; break; }
        }
        if (wine >= 0 && wine + 4 < 64) {
            argc = wine + 1; argv[argc++] = steam_exe; argv[argc++] = (char*)STEAM_OPTION_1; argv[argc++] = (char*)STEAM_OPTION_2; argv[argc] = NULL;
        }
    }
    /* An entry of a program on the games disk (winemenubuilder: Exec=env WINEPREFIX="/games/wine" wine ...) while that
     * disk is not attached: Wine would make a whole new prefix in the folder /games of the small system disk. */
    for (int k = 0; argv[k] && !aurora_games_disk(); k++)
        if (!strncmp(argv[k], "WINEPREFIX=" AURORA_GAMES_ROOT "/", sizeof("WINEPREFIX=" AURORA_GAMES_ROOT "/") - 1)) return -ENODEV;
    pid_t pid = fork();
    if (pid < 0) return -errno;
    if (!pid) {
        if (apps[i].path[0] && chdir(apps[i].path)) { const char* home = getenv("HOME"); if (home && chdir(home)) {} }
        signal(SIGPIPE, SIG_DFL); setsid(); quiet_output();
        if (steam) steam_child_setup(session);
        if (apps[i].system && !getenv("DISPLAY")) aurora_xwm_child_env();   /* an X11-only program finds Aurora's X display (Xwayland starts on its first connection) */
        execvp(argv[0], argv); _exit(127);
    }
    for (unsigned k = 0; k < sizeof(launchers) / sizeof(*launchers); k++) if (!launchers[k]) { launchers[k] = pid; break; }
    return pid;
}
bool wineapps_reaped(int pid) {
    for (unsigned k = 0; k < sizeof(launchers) / sizeof(*launchers); k++) if (pid > 0 && launchers[k] == pid) { launchers[k] = 0; return true; }
    return false;
}
static bool has_suffix(const char* path, const char* suffix) {
    size_t n = strlen(path), k = strlen(suffix); return n > k && !strcasecmp(path + n - k, suffix);
}
bool wineapps_is_windows_file(const char* path) {   /* .exe/.com need the MZ header: "example.com" may be a text file */
    static const char* const kinds[] = {".exe", ".msi", ".lnk", ".bat", ".cmd", ".com"};
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(*kinds); i++) if (has_suffix(path, kinds[i])) {
        if (i && i + 1 < sizeof(kinds) / sizeof(*kinds)) return true;
        char magic[2]; int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return false;
        bool program = read(fd, magic, 2) == 2 && magic[0] == 'M' && magic[1] == 'Z'; close(fd); return program;
    }
    return false;
}
int wineapps_open_file(const char* path) {
    if (access("/usr/bin/wine", X_OK)) return -ENOENT;
    bool steam = steam_program(path); int session = 0;   /* steam.exe of an installed client: as from Launchpad */
    if (steam) { int allowed = steam_start_allowed(&session); if (allowed) return allowed; }
    pid_t pid = fork();
    if (pid < 0) return -errno;
    if (!pid) {
        char directory[PATH_MAX]; snprintf(directory, sizeof(directory), "%s", path);
        char* slash = strrchr(directory, '/'); if (slash && slash != directory) { *slash = 0; if (chdir(directory)) {} }
        signal(SIGPIPE, SIG_DFL); setsid(); quiet_output();
        if (steam) { steam_child_setup(session); execl("/usr/bin/wine", "wine", path, STEAM_OPTION_1, STEAM_OPTION_2, (char*)NULL); _exit(127); }
        execl("/usr/bin/wine", "wine", "start", "/unix", path, (char*)NULL); _exit(127);
    }
    return pid;
}

/* ---- icons: PNG through libpng's simplified API, loaded with dlopen ---- */
typedef struct { void* opaque; uint32_t version, width, height, format, flags, colormap_entries, warning_or_error; char message[64]; } png_image_t;
static int (*png_begin)(png_image_t*, FILE*);
static int (*png_finish)(png_image_t*, const void*, void*, int32_t, void*);
static void (*png_free_image)(png_image_t*);
static bool png_ready(void) {
    static int state;   /* 0 unknown, 1 loaded, -1 unavailable */
    if (state) return state > 0;
    void* lib = dlopen("libpng16.so.16", RTLD_NOW | RTLD_LOCAL); state = -1;
    if (!lib) return false;
    png_begin = (int (*)(png_image_t*, FILE*))dlsym(lib, "png_image_begin_read_from_stdio");
    png_finish = (int (*)(png_image_t*, const void*, void*, int32_t, void*))dlsym(lib, "png_image_finish_read");
    png_free_image = (void (*)(png_image_t*))dlsym(lib, "png_image_free");
    if (png_begin && png_finish && png_free_image) state = 1;
    return state > 0;
}
static void load_icon(struct wineapp* app) {
    app->icon_tried = true;
    if (!app->icon[0] || !png_ready()) return;
    const char* home = getenv("HOME"); char file[PATH_MAX];
    static const char* const sizes[] = {"256x256", "48x48", "64x64", "32x32", "16x16"};
    for (unsigned s = 0; s <= sizeof(sizes) / sizeof(*sizes); s++) {
        if (s == sizeof(sizes) / sizeof(*sizes)) { if (app->icon[0] != '/' && !app->system) return; snprintf(file, sizeof(file), "%s", app->icon); }
        else snprintf(file, sizeof(file), "%s/.local/share/icons/hicolor/%s/apps/%s.png", home && home[0] ? home : "/home/nexus", sizes[s], app->icon);
        struct stat st; FILE* f = open_regular(file, 4 << 20, &st);
        if (!f && app->system && app->icon[0] != '/') {   /* the system's icon theme, then pixmaps */
            if (s < sizeof(sizes) / sizeof(*sizes)) snprintf(file, sizeof(file), "/usr/share/icons/hicolor/%s/apps/%s.png", sizes[s], app->icon);
            else snprintf(file, sizeof(file), "/usr/share/pixmaps/%s.png", app->icon);
            f = open_regular(file, 4 << 20, &st);
        }
        if (!f) continue;
        png_image_t image; memset(&image, 0, sizeof(image)); image.version = 1;
        if (!png_begin(&image, f)) { fclose(f); continue; }
        image.format = 0x13;   /* PNG_FORMAT_BGRA: little-endian 0xAARRGGBB words */
        if (!image.width || image.width != image.height || image.width > 512) { png_free_image(&image); fclose(f); continue; }
        uint32_t* pixels = malloc((size_t)image.width * image.height * 4);
        if (pixels && png_finish(&image, NULL, pixels, 0, NULL)) {
            fclose(f); app->pixels = pixels; app->size = (int)image.width;
            printf("[64] AURORA WINEAPPS ICON app=%s size=%d file=%s\n", app->name, app->size, file); fflush(stdout);
            return;
        }
        free(pixels); png_free_image(&image); fclose(f);
    }
}
static bool draw_icon(int icon, int x, int y, int size) {
    int i = icon - WINEAPPS_ICON_BASE;
    if (i < 0 || i >= app_count) return false;
    struct wineapp* app = &apps[i];
    if (!app->icon_tried) load_icon(app);
    if (!app->pixels) return false;
    uint32_t* canvas = fb_get_backbuffer(); int width = (int)fb_get_width(), height = (int)fb_get_height();
    if (!canvas) return false;
    for (int dy = 0; dy < size; dy++) {
        int cy = y + dy; if (cy < 0 || cy >= height) continue;
        for (int dx = 0; dx < size; dx++) {
            int cx = x + dx; if (cx < 0 || cx >= width) continue;
            uint32_t s = app->pixels[(dy * app->size / size) * app->size + dx * app->size / size], a = s >> 24;
            if (!a) continue;
            uint32_t* d = &canvas[cy * width + cx], o = *d;
            uint32_t r = (((s >> 16) & 255) * a + ((o >> 16) & 255) * (255 - a)) / 255;
            uint32_t g = (((s >> 8) & 255) * a + ((o >> 8) & 255) * (255 - a)) / 255;
            uint32_t b = ((s & 255) * a + (o & 255) * (255 - a)) / 255;
            *d = r << 16 | g << 8 | b;
        }
    }
    return true;
}
/* The dock's picture of an Android app's window: its listed icon scaled to size x size ARGB (box filter), cached. */
const uint32_t* wineapps_package_icon(const char* package, int size) {
    static struct { char package[160]; int size; uint32_t* pixels; } cache[24]; static unsigned next;
    if (!package || !package[0] || size <= 0 || size > 256) return NULL;
    for (unsigned k = 0; k < sizeof(cache) / sizeof(*cache); k++) if (cache[k].pixels && cache[k].size == size && !strcmp(cache[k].package, package)) return cache[k].pixels;
    struct wineapp* app = NULL;
    for (int i = 0; i < app_count; i++) if (apps[i].android && !strcmp(apps[i].package, package)) { app = &apps[i]; break; }
    if (!app) return NULL;
    if (!app->icon_tried) load_icon(app);
    if (!app->pixels || app->size <= 0) return NULL;
    uint32_t* out = malloc((size_t)size * size * 4); if (!out) return NULL;
    for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) {
        int x0 = x * app->size / size, x1 = (x + 1) * app->size / size, y0 = y * app->size / size, y1 = (y + 1) * app->size / size;
        if (x1 <= x0) x1 = x0 + 1; if (y1 <= y0) y1 = y0 + 1;
        uint32_t a = 0, r = 0, g = 0, b = 0, n = 0;
        for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) {
            uint32_t p = app->pixels[yy * app->size + xx], pa = p >> 24;
            a += pa; r += (p >> 16 & 255) * pa; g += (p >> 8 & 255) * pa; b += (p & 255) * pa; n++;
        }
        out[y * size + x] = a ? (a / n) << 24 | (r / a) << 16 | (g / a) << 8 | b / a : 0;
    }
    unsigned k = next++ % (sizeof(cache) / sizeof(*cache));
    free(cache[k].pixels); cache[k].pixels = out; cache[k].size = size; snprintf(cache[k].package, sizeof(cache[k].package), "%s", package);
    return out;
}
__attribute__((constructor)) static void wineapps_register(void) { ui_set_icon_hook(draw_icon); }
