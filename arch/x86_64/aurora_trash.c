/* The Trash of Files (aurora_trash.h): the freedesktop.org Trash specification 1.0 in $XDG_DATA_HOME/Trash (default
 * ~/.local/share/Trash): files/NAME holds the item, info/NAME.trashinfo its original absolute path (percent-encoded) and
 * the deletion date, so desktop environments and `gio trash --list` agree with Files. Moving is a rename(): items on
 * another file system (USB drives) are refused with EXDEV instead of being copied. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "aurora_trash.h"

static bool trash_dir(char* out, size_t size, const char* sub) {
    const char* data = getenv("XDG_DATA_HOME"); const char* home = getenv("HOME"); int n;
    if (data && data[0] == '/') n = snprintf(out, size, "%s/Trash%s%s", data, sub ? "/" : "", sub ? sub : "");
    else if (home && home[0] == '/') n = snprintf(out, size, "%s/.local/share/Trash%s%s", home, sub ? "/" : "", sub ? sub : "");
    else { errno = ENOENT; return false; }
    if (n < 0 || (size_t)n >= size) { errno = ENAMETOOLONG; return false; }
    return true;
}
static int mkdirs(const char* path) {   /* mkdir -p, 0700 for what it creates */
    char p[PATH_MAX]; snprintf(p, sizeof(p), "%s", path);
    for (char* s = p + 1; *s; s++) if (*s == '/') { *s = 0; if (mkdir(p, 0700) && errno != EEXIST) return -1; *s = '/'; }
    return mkdir(p, 0700) && errno != EEXIST ? -1 : 0;
}
bool aurora_trash_folder(char* out, size_t size) {
    char info[PATH_MAX]; if (!trash_dir(out, size, "files") || !trash_dir(info, sizeof(info), "info")) return false;
    return !mkdirs(out) && !mkdirs(info);
}
bool aurora_trash_contains(const char* folder) { char t[PATH_MAX]; return trash_dir(t, sizeof(t), "files") && !strcmp(folder, t); }
static void encode(const char* in, char* out, size_t size) {   /* RFC 2396 escaping of the path, as the spec asks */
    size_t n = 0; static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char* p = (const unsigned char*)in; *p && n + 4 < size; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("/-_.~!*'()", *p)) out[n++] = (char)*p;
        else { out[n++] = '%'; out[n++] = hex[*p >> 4]; out[n++] = hex[*p & 15]; }
    }
    out[n] = 0;
}
static bool decode(const char* in, char* out, size_t size) {
    size_t n = 0;
    for (const char* p = in; *p; p++) {
        if (n + 1 >= size) return false;
        if (*p == '%' && p[1] && p[2]) { char h[3] = {p[1], p[2], 0}; char* end; long v = strtol(h, &end, 16); if (*end || v <= 0) return false; out[n++] = (char)v; p += 2; }
        else out[n++] = *p;
    }
    out[n] = 0; return out[0] == '/';
}
int aurora_trash_move(const char* path, char* name_out, size_t name_size) {
    char files[PATH_MAX], info[PATH_MAX], real[PATH_MAX];
    if (!realpath(path, real)) return -1;
    if (!aurora_trash_folder(files, sizeof(files)) || !trash_dir(info, sizeof(info), "info")) return -1;
    if (!strncmp(real, files, strlen(files)) && (real[strlen(files)] == '/' || !real[strlen(files)])) { errno = EINVAL; return -1; }   /* already in the Trash */
    const char* base = strrchr(real, '/'); base = base && base[1] ? base + 1 : real;
    char name[NAME_MAX + 1]; char target[PATH_MAX], record[PATH_MAX + 16];
    for (int k = 1; k < 10000; k++) {   /* a unique name: NAME, NAME.2, NAME.3 ... (the info file is created exclusively first) */
        if (k == 1) snprintf(name, sizeof(name), "%s", base); else snprintf(name, sizeof(name), "%.240s.%d", base, k);
        if (snprintf(record, sizeof(record), "%s/%s.trashinfo", info, name) >= (int)sizeof(record)) { errno = ENAMETOOLONG; return -1; }
        int fd = open(record, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) { if (errno == EEXIST) continue; return -1; }
        char encoded[PATH_MAX * 3], text[PATH_MAX * 3 + 96], date[32]; time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm);
        strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &tm); encode(real, encoded, sizeof(encoded));
        int n = snprintf(text, sizeof(text), "[Trash Info]\nPath=%s\nDeletionDate=%s\n", encoded, date);
        bool ok = n > 0 && write(fd, text, (size_t)n) == n; if (close(fd)) ok = false;
        snprintf(target, sizeof(target), "%s/%s", files, name);
        if (ok && !access(target, F_OK)) { unlink(record); continue; }   /* a stray item without its info file: another name */
        int saved = !ok ? EIO : rename(real, target) ? errno : 0;
        if (saved) { unlink(record); errno = saved; return -1; }
        if (name_out) snprintf(name_out, name_size, "%s", name);
        return 0;
    }
    errno = EEXIST; return -1;
}
int aurora_trash_restore(const char* name, char* restored, size_t size) {
    char files[PATH_MAX], info[PATH_MAX], record[PATH_MAX + 16], item[PATH_MAX + 2], text[PATH_MAX * 3 + 128], original[PATH_MAX];
    if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) { errno = EINVAL; return -1; }
    if (!trash_dir(files, sizeof(files), "files") || !trash_dir(info, sizeof(info), "info")) return -1;
    snprintf(record, sizeof(record), "%s/%s.trashinfo", info, name); snprintf(item, sizeof(item), "%s/%s", files, name);
    FILE* f = fopen(record, "re"); if (!f) return -1;
    size_t n = fread(text, 1, sizeof(text) - 1, f); fclose(f); text[n] = 0;
    char* p = strstr(text, "\nPath="); if (!p) { errno = EINVAL; return -1; }
    p += 6; p[strcspn(p, "\n")] = 0;
    if (!decode(p, original, sizeof(original))) { errno = EINVAL; return -1; }
    if (!access(original, F_OK)) { errno = EEXIST; return -1; }   /* never over something that took its place */
    char parent[PATH_MAX]; snprintf(parent, sizeof(parent), "%s", original); char* slash = strrchr(parent, '/'); if (slash && slash != parent) { *slash = 0; if (mkdirs(parent)) return -1; }
    if (rename(item, original)) return -1;
    unlink(record);
    if (restored) snprintf(restored, size, "%s", original);
    return 0;
}
static int remove_one(const char* path, const struct stat* st, int flag, struct FTW* ftw) {
    (void)st; (void)ftw; return flag == FTW_DP ? rmdir(path) : unlink(path);
}
int aurora_trash_delete(const char* name) {
    char files[PATH_MAX], info[PATH_MAX], item[PATH_MAX + 2], record[PATH_MAX + 16];
    if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) { errno = EINVAL; return -1; }
    if (!trash_dir(files, sizeof(files), "files") || !trash_dir(info, sizeof(info), "info")) return -1;
    snprintf(item, sizeof(item), "%s/%s", files, name); snprintf(record, sizeof(record), "%s/%s.trashinfo", info, name);
    struct stat st; if (lstat(item, &st)) return -1;
    int r = S_ISDIR(st.st_mode) ? nftw(item, remove_one, 16, FTW_DEPTH | FTW_PHYS) : unlink(item);
    if (!r) unlink(record);
    return r;
}
int aurora_trash_empty(void) {
    char files[PATH_MAX]; if (!aurora_trash_folder(files, sizeof(files))) return -1;
    DIR* d = opendir(files); if (!d) return -1; struct dirent* e; int count = 0, failed = 0;
    while ((e = readdir(d))) { if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; if (aurora_trash_delete(e->d_name)) failed++; else count++; }
    closedir(d); if (failed) { errno = EIO; return -1; }
    return count;
}
