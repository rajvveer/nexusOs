#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "aurora_apps.h"
#include "aurora_filekit.h"
#include "aurora_launch.h"
#include "aurora_mime.h"
#include "privileged.h"
#include "../../kernel/macui.h"
extern void aurora_child_disconnect(void);

/* Twice forked, so the program belongs to init; a pipe that closes at exec reports a failed start. */
static bool start(const char* folder, const char* program, char* const argv[], char* const* environment, int variables) {
    int report[2]; if (pipe2(report, O_CLOEXEC)) return false;
    fflush(NULL); pid_t pid = fork(); if (pid < 0) { int e = errno; close(report[0]); close(report[1]); errno = e; return false; }
    if (!pid) {
        aurora_child_disconnect(); close(report[0]); setsid(); pid_t second = fork(); if (second) _exit(second < 0 ? 1 : 0);
        if (folder && chdir(folder)) {}
        for (int i = 0; i < variables; i++) putenv(environment[i]);
        execvp(program, argv); int e = errno; if (write(report[1], &e, sizeof(e))) {} _exit(127);
    }
    close(report[1]); int e = 0, first = child_status(pid);   /* 1: it could not start the second one, which would report */
    ssize_t n; do n = read(report[0], &e, sizeof(e)); while (n < 0 && errno == EINTR); close(report[0]);
    if (n == (ssize_t)sizeof(e) || first == 1) { errno = first == 1 ? EAGAIN : e; return false; }
    return true;
}
bool app_start(const char* folder, char* const argv[]) { return start(folder, argv[0], argv, NULL, 0); }
/* A program of a .desktop entry: one that only knows X11 finds Aurora's X display ($XDG_RUNTIME_DIR/aurora-x11.env, written by
 * aurora_xwm.c; Xwayland starts on its first connection). A Wayland program keeps using WAYLAND_DISPLAY. */
bool app_start_entry(char* const argv[]) {
    static char display[64], authority[300]; char* environment[2]; int count = 0; char path[PATH_MAX], line[300]; const char* run = getenv("XDG_RUNTIME_DIR");
    FILE* f = NULL; if (!getenv("DISPLAY") && run && run[0] == '/' && snprintf(path, sizeof(path), "%s/aurora-x11.env", run) < (int)sizeof(path)) f = fopen(path, "re");
    while (f && count < 2 && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "DISPLAY=:", 9)) { snprintf(display, sizeof(display), "%.60s", line); environment[count++] = display; }
        else if (!strncmp(line, "XAUTHORITY=/", 12)) { snprintf(authority, sizeof(authority), "%s", line); environment[count++] = authority; }
    }
    if (f) fclose(f);
    return start(NULL, argv[0], argv, environment, count);
}
bool app_start_aurora(const char* name, const char* argument) {
    char self[512]; ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1); if (n > 0) self[n] = 0; else strcpy(self, "/bin/aurora-app");
    char* argv[] = {self, (char*)name, (char*)argument, NULL}; return start(NULL, self, argv, NULL, 0);
}
/* The desktop's launch files: KEY=VALUE lines, the program, then its options one per line (the start page is left out). */
bool app_start_browser(const char* path) {
    static const char* const files[] = {"/nexus/chrome-desktop-gpu.args", "/nexus/chrome-desktop.args", "/nexus/apps/firefox.args"};
    static char lines[64][4096], url[12300]; bool web = !strncmp(path, "http://", 7) || !strncmp(path, "https://", 8); size_t at = (size_t)snprintf(url, sizeof(url), web ? "%.4000s" : "file://", path);
    if (!web) for (const unsigned char* p = (const unsigned char*)path; *p && at + 4 < sizeof(url); p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("/._-~", *p)) url[at++] = (char)*p; else at += (size_t)sprintf(url + at, "%%%02X", *p);
    }
    url[at] = 0;
    for (unsigned i = 0; i < sizeof(files) / sizeof(*files); i++) {
        if (!i && access("/dev/dri/renderD128", R_OK | W_OK)) continue;
        FILE* f = fopen(files[i], "re"); if (!f) continue;
        char* args[67]; int count = 0, program = -1;
        for (int n = 0; n < 64 && fgets(lines[n], sizeof(lines[n]), f); n++) {
            char* line = lines[n]; line[strcspn(line, "\r\n")] = 0;
            if (!*line || (!count && !strcmp(line, "--trace"))) continue;
            if (program < 0 && line[0] != '/' && !strchr(line, '=')) break;
            if (program < 0 && line[0] == '/') program = count;
            else if (program >= 0 && (strstr(line, "://") == line + strcspn(line, ":") || !strncmp(line, "about:", 6) || !strncmp(line, "chrome:", 7) || !strcmp(line, "--no-remote"))) continue;
            args[count++] = line;
        }
        fclose(f); if (program < 0 || access(args[program], X_OK)) continue;
        args[count++] = url; args[count] = NULL;
        if (start(NULL, args[program], args + program, args, program)) { printf("[64] AURORA OPEN BROWSER program=%s url=%s\n", args[program], url); fflush(stdout); return true; }
    }
    errno = ENOENT; return false;
}
/* The application the user chose for this type (System Settings > Default Apps). false: no choice was made, or it does not start. */
bool app_open_chosen(const char* path) {
    char id[128]; struct aurora_mime_app app; const char* type = aurora_mime_type(path); if (!aurora_mime_user_default(type, id, sizeof(id)) || !aurora_mime_find(id, &app) || !aurora_mime_launch(&app, path)) return false;
    printf("[64] AURORA OPEN path=%s type=%s chosen=%s\n", path, type, app.id); fflush(stdout); return true;
}
/* Documents, films, music and web pages: Preview and Media Player when what they need is installed, else the browser. */
bool app_open_document(const char* path) {
    const char* name = strrchr(path, '/'); enum file_kind kind = file_kind(name ? name + 1 : path, 0100644); const char* app = kind == KIND_PDF && preview_ready() ? "preview" : (kind == KIND_AUDIO || kind == KIND_VIDEO) && player_ready() ? "player" : NULL;
    if (app && app_start_aurora(app, path)) { printf("[64] AURORA OPEN path=%s app=%s\n", path, app); fflush(stdout); return true; } return app_start_browser(path);
}
/* What a file or a folder opens with, for xdg-open. An archive, a program or an unknown file is shown in its folder. */
int app_open_file(const char* path) {
    char full[PATH_MAX]; struct stat st; if (!realpath(path, full) || stat(full, &st)) { perror(path); return 2; }
    const char *name = strrchr(full, '/') + 1, *app = "files"; bool ok, browser = false; if (S_ISREG(st.st_mode) && app_open_chosen(full)) return 0;
    if (S_ISREG(st.st_mode)) switch (file_kind(name, st.st_mode & ~0111U)) {
        case KIND_IMAGE: { size_t n = strlen(name); browser = n > 4 && !strcasecmp(name + n - 4, ".svg"); app = "photos"; break; }
        case KIND_PDF: case KIND_AUDIO: case KIND_VIDEO: case KIND_WEB: browser = true; break;
        case KIND_PACKAGE: app = "package"; break;
        case KIND_CODE: case KIND_TEXT: case KIND_FILE: {   /* text, unless it holds zero bytes */
            char data[4096]; int fd = open(full, O_RDONLY | O_CLOEXEC | O_NONBLOCK); ssize_t n = fd < 0 ? -1 : read(fd, data, sizeof(data)); if (fd >= 0) close(fd);
            if (n >= 0 && !(n && memchr(data, 0, (size_t)n))) app = "notes"; break; }
        default: break;
    }
    ok = browser ? app_open_document(full) : app_start_aurora(app, full); if (!ok && browser) ok = app_start_aurora("files", full);
    printf("[64] AURORA OPEN path=%s app=%s ok=%d\n", full, browser ? "browser" : app, ok); return ok ? 0 : 4;
}
static const struct builtin_app all[] = {
        {"files", "Files", "Folders and drives", ICON_FINDER}, {"notes", "Notes", "Write something down", ICON_NOTES}, {"photos", "Photos", "Look at pictures", ICON_PHOTOS}, {"terminal", "Terminal", "A shell in tabs", ICON_TERMINAL}, {"shell", "Terminal", "A shell in tabs", ICON_TERMINAL}, {"runfile", "Terminal", "A shell in tabs", ICON_TERMINAL}, {"monitor", "Activity Monitor", "What is running", ICON_MONITOR},
        {"calculator", "Calculator", "Work it out", ICON_CALC}, {"calendar", "Calendar", "Days and events", ICON_CALENDAR}, {"paint", "Paint", "Draw a picture", ICON_PAINT}, {"minesweeper", "Minesweeper", "A short game", ICON_MINES}, {"home", "Nexus Home", "The start page", ICON_NEXUS_HOME}, {"settings", "System Settings", "Make it yours", ICON_SETTINGS}, {"network", "Network", "Connections", ICON_NETWORK},
        {"software", "Software", "Find and install programs", ICON_SOFTWARE}, {"package", "Package", "Installs a downloaded package", ICON_PACKAGE}, {"player", "Media Player", "Films and music", ICON_PLAYER}, {"preview", "Preview", "Read documents", ICON_PREVIEW}, {"screenshot", "Screenshot", "Take a picture of the screen", ICON_SCREENSHOT}, {"diskutil", "Disk Utility", "Check and erase drives", ICON_DISKUTIL}, {"screenshare", "Screen Sharing", "", ICON_SCREENSHOT},
        {"help", "Help", "Shortcuts and tips", ICON_HELP}, {"about", "About NexusOS", "This computer", ICON_INFO}, {"notifications", "Notifications", "What happened", ICON_BELL}, {"clipboard", "Clipboard", "What was copied", ICON_CLIP}, {"authenticate", "Password request", "", ICON_LOCK}};
const struct builtin_app* builtin_app(const char* name) {
    for (unsigned i = 0; name && i < sizeof(all) / sizeof(*all); i++) if (!strcmp(all[i].name, name)) return &all[i]; return NULL;
}
int app_icon_named(const char* label) {
    for (unsigned i = 0; i < sizeof(all) / sizeof(*all); i++) if (!strcasecmp(all[i].label, label)) return all[i].icon;
    return !strcasecmp(label, "Chrome") || !strcasecmp(label, "Google Chrome") ? ICON_CHROME : !strcasecmp(label, "Firefox") ? ICON_FIREFOX : -1;
}
