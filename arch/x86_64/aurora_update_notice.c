/* Notices about NexusOS core updates (aurora_update.h): an update waits for the user, the last one started, the last one
 * did not start and the previous version runs again. Each is told once: ~/.aurora/update-seen keeps the last result and
 * the last offer that were shown. The state file is looked at every 30 seconds and read when it changed; nothing is
 * shown over the greeter or the lock screen, it comes after them. "[64] AURORA UPDATE NOTICE ..." lines are for tests. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include "aurora_lock.h"
#include "aurora_session.h"
#include "aurora_update.h"

#define PERIOD_MS 30000
static struct wl_event_source* timer; static struct timespec read_at; static ino_t read_inode;
static char seen[2][200]; static bool seen_known;   /* the last result, the last offer */

static void seen_path(char* out, size_t size, const char* name) { const char* home = getenv("HOME"); snprintf(out, size, "%s/.aurora%s", home && *home ? home : "/home/nexus", name); }
static void seen_load(void) {
    char path[600], text[512]; seen_known = true; seen_path(path, sizeof(path), "/update-seen"); int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return;
    ssize_t n = read(fd, text, sizeof(text) - 1); close(fd); text[n > 0 ? n : 0] = 0; char* second = strchr(text, '\n'); if (!second) return;
    *second++ = 0; second[strcspn(second, "\n")] = 0; snprintf(seen[0], sizeof(seen[0]), "%s", text); snprintf(seen[1], sizeof(seen[1]), "%s", second);
}
static void seen_save(void) {
    char path[600], next[600], text[512]; seen_path(path, sizeof(path), ""); mkdir(path, 0700); seen_path(path, sizeof(path), "/update-seen"); seen_path(next, sizeof(next), "/update-seen.new");
    int fd = open(next, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600), n = snprintf(text, sizeof(text), "%s\n%s\n", seen[0], seen[1]); if (fd < 0) return;
    bool good = write(fd, text, (size_t)n) == n; if (close(fd) || !good || rename(next, path)) unlink(next);
}
/* shown once for `key` (which: 0 a result, 1 an offer) */
static void tell(int which, const char* key, const char* title, const char* text) {
    if (!strcmp(seen[which], key)) return;
    snprintf(seen[which], sizeof(seen[which]), "%s", key); seen_save();
    printf("[64] AURORA UPDATE NOTICE %s | %s | %s\n", key, title, text); fflush(stdout); aurora_session_notify("Software", title, text);
}
static int look(void* data) {
    (void)data; struct stat st; wl_event_source_timer_update(timer, PERIOD_MS);
    if (stat("/var/lib/nexus/update/state", &st) || (st.st_ino == read_inode && st.st_mtim.tv_sec == read_at.tv_sec && st.st_mtim.tv_nsec == read_at.tv_nsec)) return 0;
    if (!aurora_session_running(getuid()) || aurora_session_foreign() || aurora_lock_active()) return 0;
    static struct aurora_update u; if (!aurora_update_read(&u)) return 0;
    if (!seen_known) seen_load();
    read_inode = st.st_ino; read_at = st.st_mtim; char key[200], text[400], version[72] = "";
    if (sscanf(u.last, "rolled-back %71s", version) == 1) {
        snprintf(text, sizeof(text), "NexusOS %s did not start. The computer runs %s again; nothing of yours was changed.", version, u.running); tell(0, u.last, "The update did not start", text);
    } else if (sscanf(u.last, "updated %71s", version) == 1) { snprintf(text, sizeof(text), "This computer now runs NexusOS %s.", version); tell(0, u.last, "NexusOS was updated", text); }
    if (u.status == UPDATE_READY) { snprintf(key, sizeof(key), "ready %s", u.version); snprintf(text, sizeof(text), "NexusOS %s is downloaded. Install it in Software, Updates; the computer restarts once.", u.version); tell(1, key, "An update is ready", text); }
    else if (u.status == UPDATE_AVAILABLE && u.activity == UPDATE_IDLE && !u.error_code) { snprintf(key, sizeof(key), "available %s", u.version); snprintf(text, sizeof(text), "NexusOS %s can be downloaded in Software, Updates.", u.version); tell(1, key, "An update is available", text); }
    return 0;
}
void aurora_update_notices(struct wl_event_loop* loop) { timer = wl_event_loop_add_timer(loop, look, NULL); if (timer) wl_event_source_timer_update(timer, 5000); }
