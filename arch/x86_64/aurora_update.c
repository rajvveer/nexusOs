/* The state of NexusOS core updates, read from the files nexus-update leaves (aurora_update.h). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "aurora_update.h"

#define STATE_PATH "/var/lib/nexus/update/state"

static bool read_file(const char* path, char* out, size_t size) {
    out[0] = 0; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    size_t have = 0; ssize_t n; while (have + 1 < size && (n = read(fd, out + have, size - 1 - have)) > 0) have += (size_t)n;
    close(fd); out[have] = 0; return have > 0;
}
static void first_line(const char* path, char* out, size_t size) { char text[256]; read_file(path, text, sizeof(text)); text[strcspn(text, "\r\n")] = 0; snprintf(out, size, "%s", text); }
void aurora_release(char* out, size_t size) {
    char line[4096], path[64]; const char* slot = NULL; out[0] = 0;
    if (read_file("/proc/cmdline", line, sizeof(line))) for (char* p = line; (p = strstr(p, "nexus.slot=")); p += 11) if (p == line || p[-1] == ' ') slot = p + 11;   /* the last one counts, as in the kernel */
    if (slot && (*slot == 'a' || *slot == 'b')) { snprintf(path, sizeof(path), "/boot/nexus/slot-%c/VERSION", *slot); first_line(path, out, size); }
    if (!out[0]) first_line("/usr/lib/nexus/release", out, size);
}
static bool runs(int pid) {   /* the state of a run that was killed or cut off by a power loss stays behind */
    char path[48], line[512]; if (pid <= 1) return false;
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid); int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    ssize_t n = read(fd, line, sizeof(line)); close(fd); return n > 0 && memmem(line, (size_t)n, "nexus-update", 12);
}
bool aurora_update_read(struct aurora_update* u) {
    static const char* const names[] = {"none", "current", "available", "ready", "installed", "rolled-back", "unsupported"};
    static char text[24576]; int pid = 0; enum aurora_update_activity activity = UPDATE_IDLE;
    memset(u, 0, sizeof(*u)); aurora_release(u->running, sizeof(u->running)); if (!read_file(STATE_PATH, text, sizeof(text))) return false;
    for (char *save = NULL, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char* value = strstr(line, ": "); if (!value) continue; *value = 0; value += 2;
        if (!strcmp(line, "Status")) { for (int i = 0; i < 7; i++) if (!strcmp(value, names[i])) u->status = (enum aurora_update_status)i; }
        else if (!strcmp(line, "Running")) { if (!u->running[0] && strcmp(value, "factory")) snprintf(u->running, sizeof(u->running), "%s", value); }
        else if (!strcmp(line, "Version")) snprintf(u->version, sizeof(u->version), "%s", value); else if (!strcmp(line, "Reason")) snprintf(u->reason, sizeof(u->reason), "%s", value);
        else if (!strcmp(line, "Last")) snprintf(u->last, sizeof(u->last), "%s", value); else if (!strcmp(line, "Size")) u->size = atoll(value); else if (!strcmp(line, "Checked")) u->checked = atoll(value);
        else if (!strcmp(line, "Pid")) pid = atoi(value);
        else if (!strcmp(line, "Activity")) { activity = !strncmp(value, "downloading", 11) ? UPDATE_DOWNLOADING : !strcmp(value, "installing") ? UPDATE_INSTALLING : UPDATE_CHECKING; if (activity == UPDATE_DOWNLOADING) u->percent = atoi(value + 11); }
        else if (!strcmp(line, "Error")) { u->error_code = atoi(value); char* why = strchr(value, ' '); snprintf(u->error, sizeof(u->error), "%s", why ? why + 1 : value); }
        else if (!strcmp(line, "Notes")) { size_t n = strlen(u->notes); if (n + strlen(value) + 2 < sizeof(u->notes)) snprintf(u->notes + n, sizeof(u->notes) - n, "%s%s", n ? "\n" : "", value); }
    }
    if (activity != UPDATE_IDLE && runs(pid)) u->activity = activity;
    if (u->percent < 0) u->percent = 0;
    if (u->percent > 100) u->percent = 100;
    if ((u->status == UPDATE_AVAILABLE || u->status == UPDATE_READY) && !strcmp(u->version, u->running)) u->status = UPDATE_CURRENT;   /* installed another way meanwhile */
    return true;
}
