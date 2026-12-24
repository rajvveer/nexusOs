/* The removable drives in the sidebar of Files: what the desktop mounted below /media (aurora_media.c).
 * Eject unmounts every volume of that drive, then asks the kernel to stop it
 * (CDROMEJECT: SCSI START STOP UNIT; a USB stick then leaves /dev like udisks' power-off). */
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
/* Re-reads the mounts; true when the list of drives changed. */
static bool load(void) {
    FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return false;
    char line[1024], next[sizeof(signature)] = ""; struct place_drive found[DRIVES]; unsigned count = 0;
    while (fgets(line, sizeof(line), f)) {
        char* save = NULL; char* source = strtok_r(line, " ", &save); char* point = strtok_r(NULL, " ", &save);
        if (!source || !point) continue;
        unescape(source); unescape(point);
        if (!media_point(point) || count >= DRIVES || strlen(source) >= sizeof(found[0].source) || strlen(point) >= sizeof(found[0].point)) continue;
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
/* Ejecting writes everything back first, which takes a while on a slow stick: a child process does it. */
static struct { pid_t pid; int answer; struct place_drive drive; char disk[64]; } ejecting = {.answer = -1};
bool places_eject(int i) {
    if (i < 0 || i >= (int)drive_count || ejecting.pid > 0) return false;
    int ends[2]; if (pipe2(ends, O_CLOEXEC | O_NONBLOCK)) return false;
    ejecting.drive = drives[i]; disk_of(drives[i].source, ejecting.disk, sizeof(ejecting.disk)); fflush(stdout); pid_t pid = fork();
    if (pid < 0) { close(ends[0]); close(ends[1]); return false; }
    if (!pid) {
        int result[2] = {0, 0}; sync();
        for (unsigned k = 0; k < drive_count && !result[0]; k++) {
            char other[64]; disk_of(drives[k].source, other, sizeof(other)); if (!strcmp(other, ejecting.disk)) result[0] = unmount_point(drives[k].point);
        }
        if (!result[0]) { int fd = open(ejecting.disk, O_RDONLY | O_NONBLOCK | O_CLOEXEC); if (fd < 0 || ioctl(fd, CDROMEJECT, 0)) result[1] = -errno; }
        _exit(write(ends[1], result, sizeof(result)) != sizeof(result));
    }
    close(ends[1]); ejecting.pid = pid; ejecting.answer = ends[0]; return true;
}
bool places_ejected(char* message, size_t capacity, bool* failed) {
    if (ejecting.pid <= 0) return false;
    int result[2]; ssize_t n = read(ejecting.answer, result, sizeof(result)); if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
    if (n != sizeof(result)) result[0] = -EIO;
    close(ejecting.answer); ejecting.answer = -1; waitpid(ejecting.pid, NULL, 0); ejecting.pid = 0; const char* name = ejecting.drive.name; *failed = result[0] != 0;
    if (result[0] == -EBUSY) snprintf(message, capacity, "\"%s\" is in use. Close what uses it and try again.", name);
    else if (result[0]) snprintf(message, capacity, "\"%s\" could not be ejected (%s).", name, strerror(-result[0]));
    else snprintf(message, capacity, "\"%s\" can be removed safely now.", name);
    printf("[64] AURORA FILES EJECT source=%s disk=%s result=%d stop=%d\n", ejecting.drive.source, ejecting.disk, result[0], result[1]); fflush(stdout); load(); return true;
}
