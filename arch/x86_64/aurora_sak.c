/* The secure attention key (aurora_sak.h). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-server-core.h>
#include "aurora_authtext.h"
#include "aurora_sak.h"
#include "aurora_lock.h"
#include "aurora_session.h"

static bool held;   /* the Escape press was ours: so is its release */

/* The whole of /proc/PID/NAME with a zero byte after it; -1 when it cannot be read or does not fit: half of it proves nothing */
static ssize_t proc_file(pid_t pid, const char* name, char* buffer, size_t size) {
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    size_t used = 0; ssize_t n; while (used < size && (n = read(fd, buffer + used, size - used)) > 0) used += (size_t)n;
    close(fd); if (n < 0 || used == size) return -1;
    buffer[used] = 0; return (ssize_t)used;
}
/* The number after key ("\nSeccomp:") in /proc/PID/status, -1 none: of the last such line, because the program's name stands
 * before all others, its starter chooses it, and it can hold a line break and a line of its own. */
static long status_number(const char* text, const char* key) {
    const char* last = NULL; for (const char* p = text; (p = strstr(p, key)); p++) last = p;
    return last ? strtol(last + strlen(key), NULL, 10) : -1;
}
/* code loaded into the process by the dynamic loader on the environment's say, a debugger that holds it (when the kernel
 * tells: NexusOS prints TracerPid 0 for everybody so far), or a system call filter that its starter put on it: who made
 * the filter can answer the process's calls instead of the kernel - "connected", "the peer is root" - and hand it files */
static bool injected(pid_t pid) {
    static char text[65536]; ssize_t n = proc_file(pid, "environ", text, sizeof(text)); if (n < 0) return true;
    for (ssize_t i = 0; i < n; i += (ssize_t)strlen(text + i) + 1)
        if (!strncmp(text + i, "LD_PRELOAD=", 11) || !strncmp(text + i, "LD_LIBRARY_PATH=", 16) || !strncmp(text + i, "LD_AUDIT=", 9)) return true;
    if (proc_file(pid, "status", text, sizeof(text)) <= 0) return true;
    return status_number(text, "\nTracerPid:") || status_number(text, "\nSeccomp:");
}
/* It sees the files Aurora sees and root is root: in a user or mount namespace of its own the "broker" it sends the
 * password to can be anybody's program. */
static bool same_world(pid_t pid) {
    static const char* const names[] = {"user", "mnt", "pid"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) {
        char path[64], theirs[64], ours[64]; snprintf(path, sizeof(path), "/proc/%d/ns/%s", (int)pid, names[i]); ssize_t a = readlink(path, theirs, sizeof(theirs) - 1);
        snprintf(path, sizeof(path), "/proc/self/ns/%s", names[i]); ssize_t b = readlink(path, ours, sizeof(ours) - 1);
        if (a <= 0 || a != b || memcmp(theirs, ours, (size_t)a)) return false;
    }
    return true;
}
bool aurora_sak_untouched(pid_t pid) { return !injected(pid) && same_world(pid); }
/* the genuine dialog: the process image is Aurora's aurora-app (same file as /bin/aurora-app), it runs "authenticate"
 * with a command line the dialog accepts, and the loader was not told to add code to it. asks: what it is about, in the
 * dialog's own words. */
static bool genuine_dialog(pid_t pid, char* app, size_t app_size, char* action, size_t action_size, char* asks, size_t asks_size) {
    char exe[64], image[PATH_MAX], real[PATH_MAX]; snprintf(exe, sizeof(exe), "/proc/%d/exe", (int)pid);
    ssize_t n = readlink(exe, image, sizeof(image) - 1); if (n <= 0) return false; image[n] = 0;
    if (!realpath("/bin/aurora-app", real) || strcmp(image, real) || injected(pid) || !same_world(pid)) return false;
    char line[AUTH_LINE_MAX]; const char* argv[AUTH_ARGS_MAX + 1]; int argc = 0; n = proc_file(pid, "cmdline", line, sizeof(line));
    for (ssize_t i = 0; i < n && argc <= AUTH_ARGS_MAX; i += (ssize_t)strlen(line + i) + 1) argv[argc++] = line + i;
    struct auth_request ask; if (argc < 3 || strcmp(argv[1], "authenticate") || auth_parse(argc, argv, &ask)) return false;
    snprintf(action, action_size, "%s", ask.action); snprintf(app, app_size, ask.app[0] ? "\"%s\"" : "%s", ask.app[0] ? ask.app : "an application");   /* (the name is the starter's choice: a quote) */
    char command[1200]; if (ask.account) auth_account_text(ask.account, ask.accounts, asks, asks_size); else if (ask.program && auth_command_text(ask.program, ask.programs, command, sizeof(command))) snprintf(asks, asks_size, "run %s", command); else auth_action_text(ask.action, asks, asks_size);
    return true;
}
/* What /proc says about a process holds for its connection only with the kernel's word for that connection (native.h
 * SO_NEXUS_PEER_IMAGE): the program that connected is still the one that runs there, and no other process had a way into
 * it (as a debugger, through /proc/PID/mem or its descriptors, with LD_PRELOAD, whatever its environment shows by now).
 * Else a program could connect, leave the connection to a child and become /bin/aurora-app itself. Asked after /proc was
 * read: then both are about the same program. */
#define SO_NEXUS_PEER_IMAGE 0x4E585301
bool aurora_same_program(int fd) {
    int same = 0; socklen_t size = sizeof(same);
    return !getsockopt(fd, SOL_SOCKET, SO_NEXUS_PEER_IMAGE, &same, &size) && same == 1;
}
/* The dialog's connection is judged when Aurora accepts it (later the dialog closes its /proc files), the kernel's part
 * once more when the key is pressed. */
#define DIALOGS 8
struct dialog { struct wl_listener gone; struct wl_client* client; pid_t pid; char app[96], action[128], asks[1300]; };
static struct dialog dialogs[DIALOGS];
static struct wl_listener created;
static void dialog_gone(struct wl_listener* listener, void* data) {
    (void)data; struct dialog* d = wl_container_of(listener, d, gone); wl_list_remove(&d->gone.link); d->client = NULL;
}
static void client_created(struct wl_listener* listener, void* data) {
    (void)listener; struct wl_client* client = data; pid_t pid = 0; wl_client_get_credentials(client, &pid, NULL, NULL);
    char app[96], action[128], asks[1300] = ""; if (pid <= 0 || !genuine_dialog(pid, app, sizeof(app), action, sizeof(action), asks, sizeof(asks))) return;
    if (!aurora_same_program(wl_client_get_fd(client))) { printf("[64] AURORA SAK connection of pid=%d was made by another program, or somebody reached into it\n", (int)pid); fflush(stdout); return; }
    struct dialog* d = NULL; for (int i = 0; i < DIALOGS && !d; i++) if (!dialogs[i].client) d = &dialogs[i];
    if (!d) return;
    d->client = client; d->pid = pid; snprintf(d->app, sizeof(d->app), "%s", app); snprintf(d->action, sizeof(d->action), "%s", action); snprintf(d->asks, sizeof(d->asks), "%s", asks);
    d->gone.notify = dialog_gone; wl_client_add_destroy_listener(client, &d->gone);
    printf("[64] AURORA SAK dialog connected pid=%d action=%s\n", (int)pid, action); fflush(stdout);
}
void aurora_sak_init(struct wl_display* display) { created.notify = client_created; wl_display_add_client_created_listener(display, &created); }
bool aurora_sak_dialog(struct wl_client* client) { for (int i = 0; i < DIALOGS; i++) if (client && dialogs[i].client == client) return true; return false; }
bool aurora_sak_key(unsigned key, bool pressed, bool super_held) {
    if (key != KEY_ESC) return false;
    if (!pressed) { bool was = held; held = false; return was; }
    if (!super_held) return false;
    held = true;
    int count, chosen; const char* status;
    if (aurora_lock_a11y(&count, &chosen, &status)) {
        aurora_lock_sak("Secure attention key: this is the NexusOS lock screen.");
        puts("[64] AURORA SAK lock-screen genuine=1"); fflush(stdout); return true;
    }
    char app_id[96] = ""; struct wl_client* client = NULL; pid_t pid = aurora_host_focus_pid(app_id, sizeof(app_id), &client);
    const struct dialog* d = NULL; for (int i = 0; i < DIALOGS && !d; i++) if (client && dialogs[i].client == client && aurora_same_program(wl_client_get_fd(client))) d = &dialogs[i];
    if (d) {
        char text[160], words[160]; int left = (int)sizeof(text) - 1 - snprintf(text, sizeof(text), "Genuine NexusOS dialog: %s wants to ", d->app);
        if (left > 4) { auth_clean(words, sizeof(words), d->asks, strlen(d->asks) <= (size_t)left ? (size_t)left : (size_t)left - 3); strncat(text, words, (size_t)left); }   /* (what the banner holds; the dialog shows all of it) */
        aurora_shell_notice(text);
        printf("[64] AURORA SAK genuine=1 pid=%d action=%s app=%s\n[64] AURORA SAK says %s\n", (int)pid, d->action, d->app, text); fflush(stdout); return true;
    }
    printf("[64] AURORA SAK genuine=0 pid=%d app_id=%s -> lock\n", (int)pid, app_id[0] ? app_id : "-"); fflush(stdout);
    aurora_lock_now("secure-attention");
    aurora_lock_sak(pid > 0 ? "Secure attention key: the window you were using is not a NexusOS dialog. This is the real lock screen."
                            : "Secure attention key: this is the NexusOS lock screen.");
    return true;
}
