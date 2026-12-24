/* File types and default applications: aurora_mime.h. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "aurora_mime.h"

static const struct { const char* ext; const char* type; } EXT[] = {
    {"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"jpe", "image/jpeg"}, {"gif", "image/gif"},
    {"bmp", "image/bmp"}, {"webp", "image/webp"}, {"tga", "image/x-tga"}, {"ppm", "image/x-portable-pixmap"},
    {"pgm", "image/x-portable-graymap"}, {"pnm", "image/x-portable-anymap"}, {"apng", "image/apng"}, {"pdf", "application/pdf"},
    {"mp3", "audio/mpeg"}, {"ogg", "audio/ogg"}, {"oga", "audio/ogg"}, {"opus", "audio/ogg"}, {"flac", "audio/flac"},
    {"wav", "audio/x-wav"}, {"m4a", "audio/mp4"}, {"aac", "audio/aac"}, {"mp4", "video/mp4"}, {"m4v", "video/mp4"},
    {"mkv", "video/x-matroska"}, {"webm", "video/webm"}, {"avi", "video/x-msvideo"}, {"mov", "video/quicktime"},
    {"mpg", "video/mpeg"}, {"mpeg", "video/mpeg"}, {"ogv", "video/ogg"},
    {"txt", "text/plain"}, {"text", "text/plain"}, {"log", "text/plain"}, {"md", "text/markdown"}, {"c", "text/x-csrc"},
    {"h", "text/x-chdr"}, {"py", "text/x-python"}, {"sh", "application/x-shellscript"}, {"json", "application/json"},
    {"xml", "application/xml"}, {"html", "text/html"}, {"htm", "text/html"}, {"css", "text/css"}, {"js", "text/javascript"},
    {"csv", "text/csv"}, {"ini", "text/plain"}, {"conf", "text/plain"}, {"cfg", "text/plain"},
    {"zip", "application/zip"}, {"tar", "application/x-tar"}, {"tgz", "application/x-compressed-tar"},
    {"gz", "application/gzip"}, {"xz", "application/x-xz"}, {"txz", "application/x-xz-compressed-tar"},
    {"zst", "application/zstd"}, {"tzst", "application/x-zstd-compressed-tar"},
    {"deb", "application/vnd.debian.binary-package"}, {"exe", "application/x-ms-dos-executable"}, {"msi", "application/x-msi"},
    {"odt", "application/vnd.oasis.opendocument.text"}, {"ods", "application/vnd.oasis.opendocument.spreadsheet"},
    {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
    {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
};

static bool utf8_text(const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned c = p[i];
        if (!c) return false;
        if (c < 0x80) { if (c < 9 || (c > 13 && c < 32 && c != 27)) return false; i++; continue; }
        int more = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (more < 0) return false;
        if (i + (size_t)more >= n) return true;   /* cut at the end of the sample */
        for (int k = 1; k <= more; k++) if ((p[i + k] & 0xC0) != 0x80) return false;
        i += (size_t)more + 1;
    }
    return true;
}

const char* aurora_mime_type(const char* path) {
    struct stat st; if (!stat(path, &st) && S_ISDIR(st.st_mode)) return "inode/directory";
    const char* base = strrchr(path, '/'); base = base ? base + 1 : path;
    size_t n = strlen(base);
    if (n > 7 && !strcasecmp(base + n - 7, ".tar.gz")) return "application/x-compressed-tar";
    if (n > 7 && !strcasecmp(base + n - 7, ".tar.xz")) return "application/x-xz-compressed-tar";
    if (n > 8 && !strcasecmp(base + n - 8, ".tar.zst")) return "application/x-zstd-compressed-tar";
    const char* dot = strrchr(base, '.');
    if (dot && dot != base) for (size_t i = 0; i < sizeof(EXT) / sizeof(*EXT); i++) if (!strcasecmp(dot + 1, EXT[i].ext)) return EXT[i].type;
    unsigned char head[4096]; int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return "application/octet-stream";
    ssize_t got = read(fd, head, sizeof(head)); close(fd); if (got <= 0) return got == 0 ? "text/plain" : "application/octet-stream";
    size_t k = (size_t)got;
    if (k >= 8 && !memcmp(head, "\x89PNG\r\n\x1a\n", 8)) return "image/png";
    if (k >= 3 && !memcmp(head, "\xff\xd8\xff", 3)) return "image/jpeg";
    if (k >= 6 && (!memcmp(head, "GIF87a", 6) || !memcmp(head, "GIF89a", 6))) return "image/gif";
    if (k >= 12 && !memcmp(head, "RIFF", 4) && !memcmp(head + 8, "WEBP", 4)) return "image/webp";
    if (k >= 12 && !memcmp(head, "RIFF", 4) && !memcmp(head + 8, "WAVE", 4)) return "audio/x-wav";
    if (k >= 2 && head[0] == 'B' && head[1] == 'M') return "image/bmp";
    if (k >= 5 && !memcmp(head, "%PDF-", 5)) return "application/pdf";
    if (k >= 4 && !memcmp(head, "PK\3\4", 4)) return "application/zip";
    if (k >= 2 && head[0] == 0x1f && head[1] == 0x8b) return "application/gzip";
    if (k >= 6 && !memcmp(head, "\xfd" "7zXZ\0", 6)) return "application/x-xz";
    if (k >= 4 && !memcmp(head, "\x28\xb5\x2f\xfd", 4)) return "application/zstd";
    if (k >= 262 && !memcmp(head + 257, "ustar", 5)) return "application/x-tar";
    if (k >= 4 && !memcmp(head, "OggS", 4)) return "audio/ogg";
    if (k >= 4 && !memcmp(head, "fLaC", 4)) return "audio/flac";
    if (k >= 3 && !memcmp(head, "ID3", 3)) return "audio/mpeg";
    if (k >= 4 && !memcmp(head, "\x1a\x45\xdf\xa3", 4)) return "video/x-matroska";
    if (k >= 8 && !memcmp(head + 4, "ftyp", 4)) return "video/mp4";
    if (k >= 4 && !memcmp(head, "\x7f" "ELF", 4)) return "application/x-executable";
    if (k >= 2 && head[0] == 'M' && head[1] == 'Z') return "application/x-ms-dos-executable";
    return utf8_text(head, k) ? "text/plain" : "application/octet-stream";
}

/* ---------------------------------------------------------------- applications */
static const struct { const char* id; const char* name; const char* exec; const char* types; } BUILTIN[] = {
    {"nexus-preview.desktop", "Preview", "/bin/aurora-app preview %F", "image/*;application/pdf;"},
    {"nexus-player.desktop", "Media Player", "/bin/aurora-app player %F", "audio/*;video/*;"},
    {"nexus-textedit.desktop", "Text Editor", "/bin/aurora-app textedit %F",
     "text/*;application/json;application/xml;application/x-shellscript;"},
    {"nexus-notes.desktop", "Notes", "/bin/aurora-app notes %f", "text/plain;"},
    {"nexus-archive.desktop", "Archive Utility", "/bin/aurora-app archive %f",
     "application/zip;application/x-tar;application/x-compressed-tar;application/gzip;application/x-xz;"
     "application/x-xz-compressed-tar;application/zstd;application/x-zstd-compressed-tar;"},
    {"nexus-files.desktop", "Files", "/bin/aurora-app files %f", "inode/directory;"},
};
static const char* home(void) { const char* h = getenv("HOME"); return h && h[0] == '/' && strlen(h) < 200 ? h : "/home/nexus"; }

static bool type_listed(const char* list, const char* type) {   /* the ";"-separated list names type or its "major/" wildcard */
    const char* slash = strchr(type, '/'); size_t major = slash ? (size_t)(slash - type) : strlen(type);
    for (const char* p = list; *p;) {
        const char* end = strchr(p, ';'); size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n == strlen(type) && !strncasecmp(p, type, n)) return true;
        if (n == major + 2 && !strncasecmp(p, type, major) && p[major] == '/' && p[major + 1] == '*') return true;
        if (!end) break; p = end + 1;
    }
    return false;
}

/* One .desktop file: Name=, Exec=, MimeType= of [Desktop Entry]; NoDisplay/Hidden entries still handle types. */
static bool read_desktop(const char* path, const char* id, struct aurora_mime_app* app, char* types, size_t types_size) {
    FILE* f = fopen(path, "re"); if (!f) return false;
    char line[1024]; bool entry = false, have_exec = false; app->name[0] = 0; types[0] = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') { entry = !strcmp(line, "[Desktop Entry]"); continue; }
        if (!entry) continue;
        if (!strncmp(line, "Name=", 5) && !app->name[0]) snprintf(app->name, sizeof(app->name), "%s", line + 5);
        else if (!strncmp(line, "Exec=", 5)) { snprintf(app->exec, sizeof(app->exec), "%s", line + 5); have_exec = true; }
        else if (!strncmp(line, "MimeType=", 9)) snprintf(types, types_size, "%s", line + 9);
        else if (!strcmp(line, "Type=Link")) have_exec = false;
    }
    fclose(f);
    snprintf(app->id, sizeof(app->id), "%s", id);
    if (!app->name[0]) snprintf(app->name, sizeof(app->name), "%s", id);
    return have_exec;
}
static bool builtin(const char* id, struct aurora_mime_app* app) {
    for (size_t i = 0; i < sizeof(BUILTIN) / sizeof(*BUILTIN); i++) if (!strcmp(BUILTIN[i].id, id)) {
        snprintf(app->id, sizeof(app->id), "%s", BUILTIN[i].id); snprintf(app->name, sizeof(app->name), "%s", BUILTIN[i].name);
        snprintf(app->exec, sizeof(app->exec), "%s", BUILTIN[i].exec); return true;
    }
    return false;
}
bool aurora_mime_find(const char* id, struct aurora_mime_app* app) {
    if (!id || !*id || strchr(id, '/') || strstr(id, "..")) return false;
    if (builtin(id, app)) return true;
    char path[PATH_MAX], types[2048];
    snprintf(path, sizeof(path), "%s/.local/share/applications/%s", home(), id);
    if (read_desktop(path, id, app, types, sizeof(types))) return true;
    snprintf(path, sizeof(path), "/usr/share/applications/%s", id);
    return read_desktop(path, id, app, types, sizeof(types));
}
static bool have(const struct aurora_mime_app* out, int n, const char* id) { for (int i = 0; i < n; i++) if (!strcmp(out[i].id, id)) return true; return false; }
int aurora_mime_candidates(const char* type, struct aurora_mime_app* out, int max) {
    int n = 0;
    for (size_t i = 0; i < sizeof(BUILTIN) / sizeof(*BUILTIN) && n < max; i++)
        if (type_listed(BUILTIN[i].types, type) && !access("/bin/aurora-app", X_OK)) builtin(BUILTIN[i].id, &out[n++]);
    const char* dirs[2] = {NULL, "/usr/share/applications"}; char user[PATH_MAX];
    snprintf(user, sizeof(user), "%s/.local/share/applications", home()); dirs[0] = user;
    for (int d = 0; d < 2 && n < max; d++) {
        DIR* dir = opendir(dirs[d]); if (!dir) continue;
        struct dirent* e;
        while ((e = readdir(dir)) && n < max) {
            size_t len = strlen(e->d_name); if (len < 9 || strcmp(e->d_name + len - 8, ".desktop") || have(out, n, e->d_name)) continue;
            if (!strncmp(e->d_name, "nexus-", 6)) continue;   /* Aurora's own: listed above */
            char path[PATH_MAX], types[2048]; struct aurora_mime_app app;
            if (snprintf(path, sizeof(path), "%s/%s", dirs[d], e->d_name) >= (int)sizeof(path)) continue;
            if (read_desktop(path, e->d_name, &app, types, sizeof(types)) && type_listed(types, type)) out[n++] = app;
        }
        closedir(dir);
    }
    return n;
}
static bool lookup(const char* file, const char* type, char* id, size_t size) {   /* [Default Applications] type=id[;...] */
    FILE* f = fopen(file, "re"); if (!f) return false;
    char line[1024]; bool section = false, found = false; size_t n = strlen(type);
    while (!found && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') { section = !strcmp(line, "[Default Applications]"); continue; }
        if (section && !strncmp(line, type, n) && line[n] == '=') {
            char* v = line + n + 1; v[strcspn(v, ";")] = 0; if (*v) { snprintf(id, size, "%s", v); found = true; }
        }
    }
    fclose(f); return found;
}
bool aurora_mime_user_default(const char* type, char* id, size_t size) {
    char file[PATH_MAX]; snprintf(file, sizeof(file), "%s/.config/mimeapps.list", home()); return lookup(file, type, id, size);
}
bool aurora_mime_default(const char* type, struct aurora_mime_app* app) {
    char id[128];
    if (aurora_mime_user_default(type, id, sizeof(id)) && aurora_mime_find(id, app)) return true;
    if (lookup("/usr/share/applications/mimeapps.list", type, id, sizeof(id)) && aurora_mime_find(id, app)) return true;
    struct aurora_mime_app list[1]; if (aurora_mime_candidates(type, list, 1) == 1) { *app = list[0]; return true; }
    return false;
}
bool aurora_mime_set_default(const char* type, const char* id) {
    if (!type || !*type || strchr(type, '\n') || strchr(type, '=') || !id || strchr(id, '\n') || strchr(id, '/')) { errno = EINVAL; return false; }
    char dir[PATH_MAX], file[PATH_MAX], temp[PATH_MAX + 8];
    snprintf(dir, sizeof(dir), "%s/.config", home()); mkdir(dir, 0700);
    snprintf(file, sizeof(file), "%s/mimeapps.list", dir); snprintf(temp, sizeof(temp), "%s.new", file);
    FILE* in = fopen(file, "re"); FILE* out = fopen(temp, "we"); if (!out) { if (in) fclose(in); return false; }
    char line[1024]; bool section = false, written = false, seen_section = false; size_t n = strlen(type);
    while (in && fgets(line, sizeof(line), in)) {
        char copy[1024]; snprintf(copy, sizeof(copy), "%s", line); copy[strcspn(copy, "\r\n")] = 0;
        if (copy[0] == '[') {
            if (section && !written) { fprintf(out, "%s=%s;\n", type, id); written = true; }
            section = !strcmp(copy, "[Default Applications]"); if (section) seen_section = true;
        } else if (section && !strncmp(copy, type, n) && copy[n] == '=') { if (!written) { fprintf(out, "%s=%s;\n", type, id); written = true; } continue; }
        fputs(line, out); if (!strchr(line, '\n')) fputc('\n', out);
    }
    if (in) fclose(in);
    if (!written) { if (!seen_section) fputs("[Default Applications]\n", out); else if (!section) fputs("[Default Applications]\n", out); fprintf(out, "%s=%s;\n", type, id); }
    bool ok = !ferror(out); if (fclose(out)) ok = false;
    if (!ok || rename(temp, file)) { unlink(temp); return false; }
    return true;
}

/* Exec= split on blanks with "double quotes" and \ escapes (the Desktop Entry specification), field codes expanded. */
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
long aurora_mime_launch(const struct aurora_mime_app* app, const char* path) {
    char buffer[1024]; char* args[64]; int n = 0; size_t used = 0; const char* p = app->exec; bool placed = false;
    while (*p && n < 62) {
        while (*p == ' ' || *p == '\t') p++; if (!*p) break;
        char* arg = buffer + used; bool quoted = false, field = false;
        while (*p && (quoted || (*p != ' ' && *p != '\t')) && used < sizeof(buffer) - 2) {
            if (*p == '"') { quoted = !quoted; p++; continue; }
            if (*p == '\\' && p[1]) { buffer[used++] = p[1]; p += 2; continue; }
            if (*p == '%' && p[1]) {
                char code = p[1]; p += 2;
                if (code == '%') buffer[used++] = '%';
                else if (strchr("fFuU", code)) field = true;
                continue;
            }
            buffer[used++] = *p++;
        }
        buffer[used++] = 0;
        if (field) { args[n++] = (char*)path; placed = true; }
        else if (*arg) args[n++] = arg;
    }
    if (!n) { errno = ENOEXEC; return -1; }
    if (!placed && path) args[n++] = (char*)path;
    args[n] = NULL;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        setsid(); x11_env();
        if (args[0][0] == '/') execv(args[0], args); else execvp(args[0], args);
        _exit(127);
    }
    return pid;
}
int aurora_mime_open_cli(const char* path) {
    char real[PATH_MAX]; if (!realpath(path, real)) { perror("aurora-app open"); return 4; }
    const char* type = aurora_mime_type(real); struct aurora_mime_app app;
    if (!aurora_mime_default(type, &app)) { fprintf(stderr, "aurora-app open: no application handles %s (%s)\n", real, type); printf("[64] AURORA OPEN NONE type=%s\n", type); return 3; }
    long pid = aurora_mime_launch(&app, real);
    printf("[64] AURORA OPEN type=%s app=%s pid=%ld path=%s\n", type, app.id, pid, real); fflush(stdout);
    return pid > 0 ? 0 : 4;
}
