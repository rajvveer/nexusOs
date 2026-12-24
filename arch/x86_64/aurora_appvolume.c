/* Per-application volume (aurora_appvolume.h). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sound/asound.h>
#include <wayland-server.h>
#include "aurora_conf.h"
#include "aurora_appvolume.h"
#include "aurora_control.h"
#include "aurora_session.h"
#include "../../kernel/menubar.h"
#include "../../kernel/macui.h"

#define CARDS 4
#define SUBS 8
#define MAX_REMEMBERED 64
static int ctl_fd[CARDS] = {-1, -1, -1, -1};
static struct wl_event_source* ctl_source[CARDS];
static struct wl_event_loop* event_loop;
struct remembered { char app[64]; int percent; };
static struct remembered remembered[MAX_REMEMBERED]; static int remembered_count; static bool loaded;

/* ---- the kernel's view: /proc/asound status and the "PCM Playback Volume" elements ---- */
static pid_t status_of(int card, int sub, bool* capture) {   /* the opener of a substream (0: closed); capture: it records */
    char path[64], text[512]; snprintf(path, sizeof(path), "/proc/asound/card%d/pcm0p/sub%d/status", card, sub); if (capture) *capture = false;
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    ssize_t n = read(fd, text, sizeof(text) - 1); close(fd); if (n <= 0) return 0; text[n] = 0;
    if (capture) *capture = strstr(text, "direction   : capture") != NULL;
    const char* p = strstr(text, "owner_pid"); if (!p) return 0;
    p = strchr(p, ':'); return p ? (pid_t)strtol(p + 1, NULL, 10) : 0;
}
static pid_t owner_of(int card, int sub) { bool capture; pid_t pid = status_of(card, sub, &capture); return capture ? 0 : pid; }   /* playback only */
/* The characters a name keeps in the lists, in the two files and in the kernel's camera rules (v4l2.c opener_program() has
 * the same ones); anything else becomes '_', so that no program's name is more than one word of one line. */
static bool plain(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("._+-", c)); }
static void plain_name(char* name) { for (; *name; name++) if (!plain(*name)) *name = '_'; }
/* The application's name: its program's file name (the same for every run, unlike the pid). */
static bool app_of(pid_t pid, char* out, size_t size) {
    char link[64], exe[PATH_MAX]; snprintf(link, sizeof(link), "/proc/%ld/exe", (long)pid);
    ssize_t n = readlink(link, exe, sizeof(exe) - 1);
    if (n <= 0) {   /* another user's process: its comm */
        snprintf(link, sizeof(link), "/proc/%ld/comm", (long)pid); int fd = open(link, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
        n = read(fd, exe, 63); close(fd); if (n <= 0) return false; exe[n] = 0; exe[strcspn(exe, "\n")] = 0;
        snprintf(out, size, "%s", exe); plain_name(out); return out[0] != 0;
    }
    exe[n] = 0; const char* base = strrchr(exe, '/'); base = base ? base + 1 : exe;
    snprintf(out, size, "%s", base); plain_name(out); return out[0] != 0;
}
static int ctl_open(int card) {
    char path[32]; snprintf(path, sizeof(path), "/dev/snd/controlC%d", card);
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}
static bool volume_rw(int fd, int sub, int* percent, bool write) {
    struct snd_ctl_elem_value v; memset(&v, 0, sizeof(v));
    v.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER; snprintf((char*)v.id.name, sizeof(v.id.name), "PCM Playback Volume"); v.id.index = (unsigned)sub;
    if (write) { v.value.integer.value[0] = v.value.integer.value[1] = *percent; return ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v) == 0; }
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &v)) return false;
    *percent = (int)((v.value.integer.value[0] + v.value.integer.value[1] + 1) / 2); return true;
}

/* ---- what the user chose, by application (~/.aurora/app-volumes.conf: "APP=PERCENT" lines) ----
 * Aurora runs as the desktop user: in another user's home it neither reads nor writes (a link there would lead it into the
 * desktop user's files). The choices of the other users stay in memory (struct visitor, below) until the power goes off. */
static bool conf_path(char* out, size_t size) {
    if (aurora_session_foreign()) return false;
    struct passwd pw, *found = NULL; char buffer[2048];
    const char* home = !getpwuid_r(getuid(), &pw, buffer, sizeof(buffer), &found) && found ? found->pw_dir : getenv("HOME");
    if (getenv("HOME") && getenv("HOME")[0] == '/') home = getenv("HOME");
    return home && home[0] == '/' && (size_t)snprintf(out, size, "%s/" AURORA_APP_VOLUMES, home) < size;
}
static void conf_load(void) {
    char path[PATH_MAX], line[128]; remembered_count = 0; loaded = true;
    if (!conf_path(path, sizeof(path))) return;
    FILE* f = aurora_conf_read(path); if (!f) return;
    while (fgets(line, sizeof(line), f) && remembered_count < MAX_REMEMBERED) {
        char* eq = strchr(line, '='); if (!eq || eq == line || eq - line >= 64) continue;
        int percent = atoi(eq + 1); if (percent < 0 || percent > 100) continue;
        *eq = 0; plain_name(line); snprintf(remembered[remembered_count].app, sizeof(remembered[0].app), "%s", line); remembered[remembered_count++].percent = percent;
    }
    fclose(f);
}
static bool conf_save(void) {   /* false: not on the disk (another user's, or the disk refused it) */
    char path[PATH_MAX], *text = NULL; size_t size = 0; if (!conf_path(path, sizeof(path))) return false;
    FILE* f = open_memstream(&text, &size); if (!f) return false;
    fputs("# Settings > Sound: volume per application (0..100), applied when it starts playing\n", f);
    for (int i = 0; i < remembered_count; i++) fprintf(f, "%s=%d\n", remembered[i].app, remembered[i].percent);
    bool ok = !fclose(f) && aurora_conf_save(path, text, size, false); free(text);
    if (!ok) perror("aurora: app-volumes.conf");
    return ok;
}
static int remembered_percent(const char* app) {
    if (!loaded) conf_load();
    for (int i = 0; i < remembered_count; i++) if (!strcmp(remembered[i].app, app)) return remembered[i].percent;
    return -1;
}
static bool remember(const char* app, int percent) {
    if (!loaded) conf_load();
    int i = 0; while (i < remembered_count && strcmp(remembered[i].app, app)) i++;
    if (i == remembered_count) { if (remembered_count == MAX_REMEMBERED) i = remembered_count - 1; else remembered_count++; }
    snprintf(remembered[i].app, sizeof(remembered[i].app), "%s", app); remembered[i].percent = percent;
    return conf_save();
}

/* ---- Privacy & Security: microphone and camera, per application (desk3) ----
 * ~/.aurora/privacy.conf: "microphone.seen=APP", "microphone.deny=APP", "camera.seen=APP", "camera.deny=APP" (APP: the
 * program's file name, as for the volumes). A denied recorder hears silence (its capture substream's volume is 0, the
 * kernel scales what it records, sound.c); a denied program cannot open a camera: Aurora hands the active user's camera
 * rules to the kernel (prctl PR_NEXUS_CAMERA, v4l2.c: /dev/video* opens fail with EACCES, handles it already holds are
 * revoked; desk3b) and posts a notice for each refusal; without that kernel a denied camera user is stopped (SIGTERM).
 * The menu bar shows an orange dot while something records and a green one while a camera is in use (macOS-style);
 * clicking either opens System Settings. Control: "privacy" lists, "set-privacy kind=microphone|camera app=APP allow=0|1". */
#define PRIVACY_MAX 64
struct privacy { char kind[12], app[64]; bool deny; };
static struct privacy privacy[PRIVACY_MAX]; static int privacy_count; static bool privacy_loaded; static int mic_users, cam_users;
static struct wl_event_source* camera_timer;
void aurora_shell_notice(const char* text); void aurora_shell_redraw(bool everything);   /* desktop.c */
#define PR_NEXUS_CAMERA 0x4E585303
static int kernel_camera = -1;    /* the kernel refuses denied programs per open (1), or not (0: Aurora stops them) */
static long camera_refusals;      /* the kernel's refusal count last seen */
static bool privacy_path(char* out, size_t size) { char path[PATH_MAX]; if (!conf_path(path, sizeof(path))) return false; char* slash = strrchr(path, '/'); if (!slash) return false; *slash = 0; return (size_t)snprintf(out, size, "%s/privacy.conf", path) < size; }
static void privacy_load(void) {
    char path[PATH_MAX], line[160]; privacy_count = 0; privacy_loaded = true; if (!privacy_path(path, sizeof(path))) return;
    FILE* f = aurora_conf_read(path); if (!f) return;
    while (fgets(line, sizeof(line), f) && privacy_count < PRIVACY_MAX) {
        line[strcspn(line, "\r\n")] = 0; char* dot = strchr(line, '.'); char* eq = strchr(line, '='); if (!dot || !eq || dot > eq) continue;
        struct privacy* p = &privacy[privacy_count]; *dot = 0; *eq = 0;
        if ((strcmp(line, "microphone") && strcmp(line, "camera")) || (strcmp(dot + 1, "seen") && strcmp(dot + 1, "deny")) || !eq[1] || strlen(eq + 1) >= sizeof(p->app)) continue;
        plain_name(eq + 1);
        int found = -1; for (int i = 0; i < privacy_count; i++) if (!strcmp(privacy[i].kind, line) && !strcmp(privacy[i].app, eq + 1)) found = i;
        if (found >= 0) { if (!strcmp(dot + 1, "deny")) privacy[found].deny = true; continue; }
        snprintf(p->kind, sizeof(p->kind), "%s", line); snprintf(p->app, sizeof(p->app), "%s", eq + 1); p->deny = !strcmp(dot + 1, "deny"); privacy_count++;
    }
    fclose(f);
}
static bool privacy_save(void) {   /* false: not on the disk */
    char path[PATH_MAX], *text = NULL; size_t size = 0; if (!privacy_path(path, sizeof(path))) return false;
    FILE* f = open_memstream(&text, &size); if (!f) return false;
    fputs("# System Settings > Privacy & Security: programs that used the microphone or a camera, and the ones denied\n", f);
    for (int i = 0; i < privacy_count; i++) fprintf(f, "%s.%s=%s\n", privacy[i].kind, privacy[i].deny ? "deny" : "seen", privacy[i].app);
    bool ok = !fclose(f) && aurora_conf_save(path, text, size, true); free(text);
    if (!ok) perror("aurora: privacy.conf");
    return ok;
}
static struct privacy* privacy_entry(const char* kind, const char* app, bool add) {
    if (!privacy_loaded) privacy_load();
    for (int i = 0; i < privacy_count; i++) if (!strcmp(privacy[i].kind, kind) && !strcmp(privacy[i].app, app)) return &privacy[i];
    if (!add || privacy_count == PRIVACY_MAX) return NULL;
    struct privacy* p = &privacy[privacy_count++]; snprintf(p->kind, sizeof(p->kind), "%s", kind); snprintf(p->app, sizeof(p->app), "%s", app); p->deny = false;
    privacy_save(); return p;
}
static void count_recorders(void) {
    int n = 0; for (int card = 0; card < CARDS; card++) if (ctl_fd[card] >= 0) for (int sub = 0; sub < SUBS; sub++) { bool capture; if (status_of(card, sub, &capture) > 0 && capture) n++; }
    if (n != mic_users) { bool on = n > 0, was = mic_users > 0; mic_users = n; if (on != was) { printf("[64] AURORA PRIVACY microphone in use %s\n", on ? "on" : "off"); fflush(stdout); aurora_shell_redraw(false); } }
}
static void microphone_opened(int card, int sub, pid_t pid) {
    char app[64]; if (!app_of(pid, app, sizeof(app))) return;
    struct privacy* p = privacy_entry("microphone", app, true); bool deny = p && p->deny;
    if (deny && ctl_fd[card] >= 0) { int zero = 0; volume_rw(ctl_fd[card], sub, &zero, true); char text[160]; snprintf(text, sizeof(text), "%s cannot use the microphone (Privacy & Security).", app); aurora_shell_notice(text); }
    printf("[64] AURORA PRIVACY microphone %s app=%s pid=%ld card=%d sub=%d\n", deny ? "denied" : "allowed", app, (long)pid, card, sub); fflush(stdout);
}
/* The active user's camera.deny entries -> the kernel's rules for that uid (replacing what it had for the uid). */
static void camera_rules_push(void) {
    if (kernel_camera == 0) return;
    long count = prctl(PR_NEXUS_CAMERA, 0, 0, 0, 0);
    if (count < 0) { kernel_camera = 0; return; }
    if (kernel_camera < 0) camera_refusals = count;
    unsigned uid = aurora_session_active_uid(); int denied = 0; if (!uid) uid = (unsigned)getuid();   /* the boot session recorded before the root phase ended */
    if (!privacy_loaded) privacy_load();
    if (prctl(PR_NEXUS_CAMERA, 3, (unsigned long)uid, 0, 0)) { kernel_camera = 0; return; }   /* not allowed to (not pid 1): the old way */
    kernel_camera = 1;
    for (int i = 0; i < privacy_count; i++) if (privacy[i].deny && !strcmp(privacy[i].kind, "camera")) {
        if (prctl(PR_NEXUS_CAMERA, 1, (unsigned long)uid, (unsigned long)privacy[i].app, 0)) printf("[64] AURORA PRIVACY camera rule app=%s: %s\n", privacy[i].app, strerror(errno));
        else denied++;
    }
    printf("[64] AURORA PRIVACY camera rules uid=%u denied=%d kernel=1\n", uid, denied); fflush(stdout);
}
static void camera_refused_notice(void) {   /* the kernel refused an open since the last look */
    if (kernel_camera != 1) return;
    long count = prctl(PR_NEXUS_CAMERA, 0, 0, 0, 0); if (count <= camera_refusals) return;
    struct { uint32_t uid; char program[64]; } last; memset(&last, 0, sizeof(last));
    long fresh = count - camera_refusals; camera_refusals = count;
    if (prctl(PR_NEXUS_CAMERA, 4, (unsigned long)&last, sizeof(last), 0)) return;
    last.program[sizeof(last.program) - 1] = 0;
    unsigned active = aurora_session_active_uid(); if (!active) active = (unsigned)getuid(); bool here = last.uid == active;
    printf("[64] AURORA PRIVACY camera refused app=%s uid=%u opens=%ld%s\n", last.program, last.uid, fresh, here ? "" : " (background session: no notice)"); fflush(stdout);
    if (here) { char text[160]; snprintf(text, sizeof(text), "%s cannot use the camera (Privacy & Security).", last.program); aurora_shell_notice(text); }
}
static int camera_scan(void* data) {   /* who has /dev/video* open (only while cameras exist) */
    (void)data; int users = 0; DIR* proc = opendir("/proc"); struct dirent* e;
    camera_refused_notice();
    while (proc && (e = readdir(proc))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char dir[64], link[96], target[128]; snprintf(dir, sizeof(dir), "/proc/%s/fd", e->d_name); DIR* fds = opendir(dir); struct dirent* f; bool uses = false;
        while (fds && !uses && (f = readdir(fds))) { if (f->d_name[0] == '.') continue; snprintf(link, sizeof(link), "%s/%s", dir, f->d_name); ssize_t n = readlink(link, target, sizeof(target) - 1); if (n > 0) { target[n] = 0; uses = !strncmp(target, "/dev/video", 10); } }
        if (fds) closedir(fds);
        if (!uses) continue;
        pid_t pid = (pid_t)atoi(e->d_name); char app[64]; if (!app_of(pid, app, sizeof(app))) continue;
        struct privacy* p = privacy_entry("camera", app, true);
        if (p && p->deny && kernel_camera == 1) continue;   /* the kernel revoked its handles: it runs on without the camera */
        if (p && p->deny) { kill(pid, SIGTERM); char text[160]; snprintf(text, sizeof(text), "%s cannot use the camera (Privacy & Security): it was stopped.", app); aurora_shell_notice(text);
            printf("[64] AURORA PRIVACY camera denied app=%s pid=%ld stopped\n", app, (long)pid); fflush(stdout); continue; }
        users++;
    }
    if (proc) closedir(proc);
    if (users != cam_users) { bool on = users > 0, was = cam_users > 0; cam_users = users; if (on != was) { printf("[64] AURORA PRIVACY camera in use %s\n", on ? "on" : "off"); fflush(stdout); aurora_shell_redraw(false); } }
    if (camera_timer) wl_event_source_timer_update(camera_timer, access("/dev/video0", F_OK) ? 10000 : 2000);
    return 0;
}
static int dots_width(void) { return (mic_users > 0 || cam_users > 0) ? (mic_users > 0 && cam_users > 0 ? 30 : 16) : 0; }
static void dots_draw(int x, int cy) { int at = x + 6; if (cam_users > 0) { ui_circle(at, cy, 5, 0x32D74B, 255); at += 14; } if (mic_users > 0) ui_circle(at, cy, 5, 0xFF9F0A, 255); }
static const menubar_status_t privacy_dots = {dots_width, dots_draw, 50 /* UI_ACT_SETTINGS */};
static bool control_privacy(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t size) {
    (void)args; (void)body; (void)error; (void)size; if (!privacy_loaded) privacy_load();
    for (int i = 0; i < privacy_count; i++) aurora_control_print(reply, "%s app=%s allow=%d\n", privacy[i].kind, privacy[i].app, !privacy[i].deny);
    aurora_control_print(reply, "in-use microphone=%d camera=%d\n", mic_users, cam_users); return true;
}
static bool control_set_privacy(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t size) {
    (void)body; char kind[16], app[64]; int allow;
    if (sscanf(args, "kind=%15s app=%63s allow=%d", kind, app, &allow) != 3 || (strcmp(kind, "microphone") && strcmp(kind, "camera"))) { snprintf(error, size, "usage: set-privacy kind=microphone|camera app=APP allow=0|1"); return false; }
    for (const char* c = app; *c; c++) if (!plain(*c)) { snprintf(error, size, "a program's name has letters, digits and . _ + - only"); return false; }
    struct privacy* p = privacy_entry(kind, app, true); if (!p) { snprintf(error, size, "too many programs"); return false; }
    p->deny = !allow; if (!privacy_save()) aurora_control_print(reply, "not-saved\n");
    if (!strcmp(kind, "camera")) camera_rules_push();   /* at once: new opens refused, open handles revoked (or allowed again) */
    if (!strcmp(kind, "microphone")) for (int card = 0; card < CARDS; card++) for (int sub = 0; sub < SUBS; sub++) {   /* recording now: at once */
        bool capture; pid_t pid = status_of(card, sub, &capture); char who[64];
        if (pid > 0 && capture && app_of(pid, who, sizeof(who)) && !strcmp(who, app) && ctl_fd[card] >= 0) { int percent = allow ? 100 : 0; volume_rw(ctl_fd[card], sub, &percent, true); } }
    printf("[64] AURORA PRIVACY set kind=%s app=%s allow=%d\n", kind, app, allow); fflush(stdout); return true;
}

/* ---- control events: a substream opened -> its application's remembered volume ---- */
static void substream_opened(int card, int sub) {
    bool capture; pid_t recorder = status_of(card, sub, &capture); count_recorders();
    if (recorder > 0 && capture) { microphone_opened(card, sub, recorder); return; }
    pid_t pid = owner_of(card, sub); char app[64]; if (pid <= 0 || !app_of(pid, app, sizeof(app))) return;
    int percent = remembered_percent(app); if (percent < 0 || percent == 100) return;
    if (ctl_fd[card] >= 0 && volume_rw(ctl_fd[card], sub, &percent, true)) {
        printf("[64] AURORA APP VOLUME applied app=%s pid=%ld card=%d sub=%d percent=%d\n", app, (long)pid, card, sub, percent); fflush(stdout);
    }
}
static int ctl_ready(int fd, uint32_t mask, void* data) {
    int card = (int)(intptr_t)data; (void)mask;
    for (;;) {
        struct snd_ctl_event e; ssize_t n = read(fd, &e, sizeof(e));
        if (n != (ssize_t)sizeof(e)) {
            if (n < 0 && errno == EAGAIN) return 0;
            if (n < 0 && (errno == ENODEV || errno == EBADFD)) { wl_event_source_remove(ctl_source[card]); ctl_source[card] = NULL; close(fd); ctl_fd[card] = -1; }   /* card gone */
            return 0;
        }
        if (e.type != SNDRV_CTL_EVENT_ELEM || !(e.data.elem.mask & SNDRV_CTL_EVENT_MASK_INFO) || strcmp((const char*)e.data.elem.id.name, "PCM Playback Volume")) continue;
        if (e.data.elem.id.index < SUBS) substream_opened(card, (int)e.data.elem.id.index);   /* INFO: opened (or closed: no owner then) */
    }
}
static void watch_cards(void) {
    for (int card = 0; card < CARDS && event_loop; card++) {
        if (ctl_fd[card] >= 0) continue;
        int fd = ctl_open(card); if (fd < 0) continue;
        int on = 1; if (ioctl(fd, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &on)) { close(fd); continue; }
        ctl_source[card] = wl_event_loop_add_fd(event_loop, fd, WL_EVENT_READABLE, ctl_ready, (void*)(intptr_t)card);
        if (!ctl_source[card]) { close(fd); continue; }
        ctl_fd[card] = fd;
    }
}

/* ---- control socket ---- */
static bool control_list(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t size) {
    (void)args; (void)body; (void)error; (void)size; watch_cards();
    for (int card = 0; card < CARDS; card++) {
        int fd = ctl_fd[card] >= 0 ? ctl_fd[card] : ctl_open(card); if (fd < 0) continue;
        for (int sub = 0; sub < SUBS; sub++) {
            pid_t pid = owner_of(card, sub); char app[64]; int percent = 100;
            if (pid <= 0 || !app_of(pid, app, sizeof(app)) || !volume_rw(fd, sub, &percent, false)) continue;
            aurora_control_print(reply, "app card=%d sub=%d pid=%ld volume=%d name=%s\n", card, sub, (long)pid, percent, app);
        }
        if (fd != ctl_fd[card]) close(fd);
    }
    return true;
}
static bool control_set(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t size) {
    (void)body; int card = -1, sub = -1, percent = -1;
    if (sscanf(args, "card=%d sub=%d percent=%d", &card, &sub, &percent) != 3 || card < 0 || card >= CARDS || sub < 0 || sub >= SUBS || percent < 0 || percent > 100) {
        snprintf(error, size, "usage: set-app-volume card=N sub=M percent=0..100"); return false; }
    pid_t pid = owner_of(card, sub); char app[64];
    if (pid <= 0 || !app_of(pid, app, sizeof(app))) { snprintf(error, size, "nothing plays on card %d substream %d", card, sub); return false; }
    int fd = ctl_fd[card] >= 0 ? ctl_fd[card] : ctl_open(card);
    bool ok = fd >= 0 && volume_rw(fd, sub, &percent, true); int saved = errno;
    if (fd >= 0 && fd != ctl_fd[card]) close(fd);
    if (!ok) { snprintf(error, size, "cannot set the volume: %s", strerror(saved)); return false; }
    bool stored = remember(app, percent);
    printf("[64] AURORA APP VOLUME set app=%s pid=%ld card=%d sub=%d percent=%d\n", app, (long)pid, card, sub, percent); fflush(stdout);
    aurora_control_print(reply, "app %s volume %d\n%s", app, percent, stored ? "" : "not-saved\n"); return true;
}
void aurora_appvolume_init(struct wl_event_loop* loop) {
    event_loop = loop; watch_cards();
    aurora_control_register("app-volumes", false, control_list);
    aurora_control_register("set-app-volume", false, control_set);
    aurora_control_register("privacy", false, control_privacy); aurora_control_register("set-privacy", false, control_set_privacy);
    menubar_status_add(&privacy_dots);
    camera_timer = wl_event_loop_add_timer(loop, camera_scan, NULL); if (camera_timer) wl_event_source_timer_update(camera_timer, 3000);
    camera_rules_push();
}
/* The choices of a user who is not the desktop user, while someone else has the screen; one for each who had it. */
static struct visitor { struct visitor* next; unsigned uid; int volumes, programs; struct remembered volume[MAX_REMEMBERED]; struct privacy program[PRIVACY_MAX]; } *visitors;
void aurora_appvolume_session_changed(void) {
    static struct visitor* here;   /* whose choices are in use now; NULL: the desktop user's, which are on the disk */
    if (here) { here->volumes = remembered_count; memcpy(here->volume, remembered, sizeof(remembered)); here->programs = privacy_count; memcpy(here->program, privacy, sizeof(privacy)); here = NULL; }
    loaded = privacy_loaded = false; remembered_count = privacy_count = 0;
    if (aurora_session_foreign()) {
        unsigned uid = aurora_session_active_uid(); for (here = visitors; here && here->uid != uid;) here = here->next;
        if (!here && (here = calloc(1, sizeof(*here)))) { here->uid = uid; here->next = visitors; visitors = here; }
        if (here) { remembered_count = here->volumes; memcpy(remembered, here->volume, sizeof(remembered)); privacy_count = here->programs; memcpy(privacy, here->program, sizeof(privacy)); }
        else perror("aurora: another user's volumes and permissions");
        loaded = privacy_loaded = true;
    }
    if (event_loop) camera_rules_push();   /* that user's camera rules */
}
