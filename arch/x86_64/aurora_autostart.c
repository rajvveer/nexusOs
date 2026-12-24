/* Login items (desk3): the XDG autostart specification for the desktop user's session.
 * At start Aurora runs every .desktop file of ~/.config/autostart and /etc/xdg/autostart (a user file hides the system
 * one of the same name) unless Hidden=true, X-GNOME-Autostart-enabled=false, an OnlyShowIn= without Aurora/NexusOS or a
 * NotShowIn= with it, or a TryExec= that is not installed. Exec= field codes are dropped. System Settings > Login Items
 * (aurora_settings_startup.c) edits the user's files. "[64] AURORA AUTOSTART ..." lines for tests. */
#define _GNU_SOURCE
#include <dirent.h>
#include <limits.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "aurora_autostart.h"

static const char* home(void) { const char* h = getenv("HOME"); if (h && h[0] == '/') return h; struct passwd* p = getpwuid(getuid()); return p && p->pw_dir ? p->pw_dir : "/home/nexus"; }
static bool listed(const char* list, const char* a, const char* b) {
    char copy[256]; snprintf(copy, sizeof(copy), "%s", list);
    for (char* s = NULL, *t = strtok_r(copy, ";", &s); t; t = strtok_r(NULL, ";", &s)) if (!strcasecmp(t, a) || !strcasecmp(t, b)) return true;
    return false;
}
/* desk3b (app3b's gap): an X11-only program started from a .desktop entry finds Aurora's rootless X display (Xwayland
 * starts on its first connection; $XDG_RUNTIME_DIR/aurora-x11.env, written by aurora_xwm.c). Wayland programs keep using
 * WAYLAND_DISPLAY. Called in the forked child only. */
static void x11_env(void) {
    if (getenv("DISPLAY")) return;
    const char* run = getenv("XDG_RUNTIME_DIR"); if (!run || run[0] != '/') return;
    char path[256], line[200]; snprintf(path, sizeof(path), "%s/aurora-x11.env", run);
    FILE* f = fopen(path, "re"); if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "DISPLAY=:", 9)) setenv("DISPLAY", line + 8, 1);
        else if (!strncmp(line, "XAUTHORITY=/", 12)) setenv("XAUTHORITY", line + 11, 1);
    }
    fclose(f);
}
static void launch(const char* file, const char* name) {
    FILE* f = fopen(file, "re"); if (!f) return;
    char line[1024], exec[1024] = "", only[256] = "", not_in[256] = "", try_exec[512] = ""; bool entry = false, hidden = false;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') { entry = !strcmp(line, "[Desktop Entry]"); continue; }
        if (!entry) continue;
        if (!strncmp(line, "Exec=", 5)) snprintf(exec, sizeof(exec), "%s", line + 5);
        else if (!strcmp(line, "Hidden=true") || !strcmp(line, "X-GNOME-Autostart-enabled=false")) hidden = true;
        else if (!strncmp(line, "OnlyShowIn=", 11)) snprintf(only, sizeof(only), "%s", line + 11);
        else if (!strncmp(line, "NotShowIn=", 10)) snprintf(not_in, sizeof(not_in), "%s", line + 10);
        else if (!strncmp(line, "TryExec=", 8)) snprintf(try_exec, sizeof(try_exec), "%s", line + 8);
    }
    fclose(f);
    const char* why = hidden ? "disabled" : !exec[0] ? "no Exec" : only[0] && !listed(only, "Aurora", "NexusOS") ? "OnlyShowIn" : not_in[0] && listed(not_in, "Aurora", "NexusOS") ? "NotShowIn" : NULL;
    if (!why && try_exec[0] && (try_exec[0] == '/' ? access(try_exec, X_OK) : 0)) why = "TryExec missing";
    if (why) { printf("[64] AURORA AUTOSTART SKIP name=%s why=%s\n", name, why); fflush(stdout); return; }
    char buffer[1024], *args[32]; int n = 0; size_t used = 0; const char* p = exec;   /* split, drop field codes */
    while (*p && n < 31) {
        while (*p == ' ') p++; if (!*p) break;
        char* arg = buffer + used; bool quoted = false;
        while (*p && (quoted || *p != ' ') && used < sizeof(buffer) - 2) {
            if (*p == '"') { quoted = !quoted; p++; continue; }
            if (*p == '\\' && p[1]) { buffer[used++] = p[1]; p += 2; continue; }
            if (*p == '%' && p[1]) { if (p[1] == '%') buffer[used++] = '%'; p += 2; continue; }
            buffer[used++] = *p++;
        }
        buffer[used++] = 0; if (*arg) args[n++] = arg;
    }
    if (!n) return; args[n] = NULL;
    pid_t pid = fork();
    if (!pid) { setsid(); x11_env(); if (args[0][0] == '/') execv(args[0], args); else execvp(args[0], args); _exit(127); }
    printf("[64] AURORA AUTOSTART name=%s pid=%ld exec=%s\n", name, (long)pid, args[0]); fflush(stdout);
}
void aurora_autostart_run(void) {
    char user_dir[PATH_MAX]; snprintf(user_dir, sizeof(user_dir), "%s/.config/autostart", home());
    const char* dirs[2] = {user_dir, "/etc/xdg/autostart"};
    char seen[64][NAME_MAX + 1]; int count = 0;
    for (int d = 0; d < 2; d++) {
        DIR* dir = opendir(dirs[d]); if (!dir) continue; struct dirent* e;
        while ((e = readdir(dir))) {
            size_t len = strlen(e->d_name); if (len < 9 || strcmp(e->d_name + len - 8, ".desktop")) continue;
            bool dup = false; for (int i = 0; i < count; i++) if (!strcmp(seen[i], e->d_name)) dup = true;
            if (dup || count >= 64) continue;
            snprintf(seen[count++], NAME_MAX + 1, "%s", e->d_name);
            char file[PATH_MAX]; if (snprintf(file, sizeof(file), "%s/%s", dirs[d], e->d_name) < (int)sizeof(file)) launch(file, e->d_name);
        }
        closedir(dir);
    }
}
