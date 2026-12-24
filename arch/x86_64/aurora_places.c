/* The removable drives in the sidebar of Files: what the desktop mounted below /media (aurora_media.c).
 * Eject goes through the root disk service nexus-diskd (the mounts are root's, the session owns no block device): it
 * unmounts every volume of that drive and stops it (SCSI START STOP UNIT; a USB stick then leaves /dev like udisks'
 * power-off). On a system without the service the old direct calls remain. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/cdrom.h>
#include "aurora_places.h"
#include "nexus_diskd.h"

#define DRIVES 8
static struct place_drive drives[DRIVES];
static unsigned drive_count;
static char signature[4096];
static uint64_t checked;

static void unescape(char* text) {
    char* out = text;
    for (char* in = text; *in; ) {
        if (in[0] == '\\' && in[1] >= '0' && in[1] <= '3' && in[2] >= '0' && in[2] <= '7' && in[3] >= '0' && in[3] <= '7') {
            *out++ = (char)((in[1] - '0') << 6 | (in[2] - '0') << 3 | (in[3] - '0')); in += 4;
        } else *out++ = *in++;
    }
    *out = 0;
}
static bool media_point(const char* point) { return !strncmp(point, "/media/", 7) || !strncmp(point, "/run/media/", 11); }
static bool can_enter(const char* point) {   /* another user's drives are in a folder that only that user can enter */
    char folder[1024]; const char* leaf = strrchr(point, '/'); snprintf(folder, sizeof(folder), "%.*s", (int)(leaf - point), point); return !access(folder, X_OK);
}
/* Re-reads the mounts; true when the list of drives changed. */
static bool load(void) {
    FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return false;
    char line[1024], next[sizeof(signature)] = ""; struct place_drive found[DRIVES]; unsigned count = 0;
    while (fgets(line, sizeof(line), f)) {
        char* save = NULL; char* source = strtok_r(line, " ", &save); char* point = strtok_r(NULL, " ", &save);
        if (!source || !point) continue;
        unescape(source); unescape(point);
        if (!media_point(point) || count >= DRIVES || strlen(source) >= sizeof(found[0].source) || strlen(point) >= sizeof(found[0].point) || !can_enter(point)) continue;
        strcpy(found[count].source, source); strcpy(found[count].point, point);
        const char* leaf = strrchr(point, '/'); snprintf(found[count].name, sizeof(found[count].name), "%s", leaf ? leaf + 1 : point);
        if (strlen(next) + strlen(point) + 2 < sizeof(next)) { strcat(next, point); strcat(next, "\n"); }
        count++;
    }
    fclose(f);
    bool changed = strcmp(next, signature) != 0;
    memcpy(drives, found, sizeof(found)); drive_count = count; strcpy(signature, next);
    return changed;
}
bool places_tick(void) {
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    if (checked && ms - checked < 500) return false;
    checked = ms; return load();
}
/* Every mounted volume of the drive that holds `source` (sdb1, sdb2 -> sdb). */
static void disk_of(const char* source, char* disk, size_t capacity) {
    snprintf(disk, capacity, "%s", source);
    size_t n = strlen(disk);
    if (n > 5 && !strncmp(disk, "/dev/sd", 7)) { while (n > 7 && disk[n - 1] >= '0' && disk[n - 1] <= '9') disk[--n] = 0; return; }
    char* p = strrchr(disk, 'p');   /* nvme0n1p1, loop0p1, mmcblk0p1 */
    if (p && p > disk + 5 && p[-1] >= '0' && p[-1] <= '9' && p[1] >= '0' && p[1] <= '9') *p = 0;
}
static int unmount_point(const char* point) {
    if (umount2(point, 0)) return -errno;
    rmdir(point);   /* a FUSE mount's directory (the kernel removes the ones it created) */
    return 0;
}
int places_count(void) { if (!checked) places_tick(); return (int)drive_count; }
const struct place_drive* places_drive(int i) { return i >= 0 && i < (int)drive_count ? &drives[i] : NULL; }
/* Ejecting writes everything back first, which takes a while on a slow stick, and may ask for a password: a child process does it. */
struct eject_result { int error, stop; bool service; char detail[300]; };   /* detail: the words of the disk service */
static struct { pid_t pid; int answer; struct place_drive drive; char disk[64]; } ejecting = {.answer = -1};
static void eject_through_service(const char* source, struct eject_result* r) {
    char request[128], reply[600]; snprintf(request, sizeof(request), "EJECT %s", source); r->service = true;
    bool ok = diskd_request(request, NULL, reply, sizeof(reply), true, "Files") && !strncmp(reply, "OK", 2); reply[strcspn(reply, "\n")] = 0;
    const char* text = strchr(reply, ' '); snprintf(r->detail, sizeof(r->detail), "%.290s", text ? text + 1 : ""); r->error = ok ? 0 : -EIO; r->stop = ok && strstr(reply, "safe to remove") ? -EIO : 0;
}
bool places_eject(int i) {
    if (i < 0 || i >= (int)drive_count || ejecting.pid > 0) return false;
    int ends[2]; if (pipe2(ends, O_CLOEXEC | O_NONBLOCK)) return false;
    ejecting.drive = drives[i]; disk_of(drives[i].source, ejecting.disk, sizeof(ejecting.disk)); fflush(stdout); pid_t pid = fork();
    if (pid < 0) { close(ends[0]); close(ends[1]); return false; }
    if (!pid) {
        struct eject_result result; memset(&result, 0, sizeof(result)); sync();
        if (!access("/usr/libexec/nexus-diskd", X_OK) || !access(DISKD_SOCKET, F_OK)) { eject_through_service(ejecting.drive.source, &result); _exit(write(ends[1], &result, sizeof(result)) != sizeof(result)); }
        for (unsigned k = 0; k < drive_count && !result.error; k++) {
            char other[64]; disk_of(drives[k].source, other, sizeof(other)); if (!strcmp(other, ejecting.disk)) result.error = unmount_point(drives[k].point);
        }
        if (!result.error) { int fd = open(ejecting.disk, O_RDONLY | O_NONBLOCK | O_CLOEXEC); if (fd < 0 || ioctl(fd, CDROMEJECT, 0)) result.stop = -errno; }
        _exit(write(ends[1], &result, sizeof(result)) != sizeof(result));
    }
    close(ends[1]); ejecting.pid = pid; ejecting.answer = ends[0]; return true;
}
bool places_ejected(char* message, size_t capacity, bool* failed) {
    if (ejecting.pid <= 0) return false;
    struct eject_result result; ssize_t n = read(ejecting.answer, &result, sizeof(result)); if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
    if (n != sizeof(result)) { memset(&result, 0, sizeof(result)); result.error = -EIO; }
    close(ejecting.answer); ejecting.answer = -1; waitpid(ejecting.pid, NULL, 0); ejecting.pid = 0; const char* name = ejecting.drive.name; *failed = result.error != 0;
    if (result.error && !strcmp(result.detail, "cancelled")) snprintf(message, capacity, "\"%s\" was not ejected.", name);
    else if (result.error == -EBUSY || strstr(result.detail, " is in use")) snprintf(message, capacity, "\"%s\" is in use. Close what uses it and try again.", name);
    else if (result.error) snprintf(message, capacity, "\"%s\" could not be ejected (%s).", name, result.detail[0] ? result.detail : strerror(-result.error));
    else snprintf(message, capacity, "\"%s\" can be removed safely now.", name);
    printf("[64] AURORA FILES EJECT source=%s disk=%s result=%d stop=%d via=%s detail=%s\n", ejecting.drive.source, ejecting.disk, result.error, result.stop, result.service ? "nexus-diskd" : "files", result.detail[0] ? result.detail : "-"); fflush(stdout); load(); return true;
}
