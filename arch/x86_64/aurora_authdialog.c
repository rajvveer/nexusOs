/* The Aurora authentication agent for the authorization broker (aurora_authdialog.h). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_auth.h"
#include "aurora_authdialog.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

#define TRIES 5            /* the account helper's tally (aurora_auth.c / nexus-auth) */
#define LOCKOUT_S 60       /* how long the dialog refuses input after the broker reports the lockout */

/* ---------------------------------------------------------------- the broker */
bool aurora_authz_request(const char* line, char* reply, size_t size) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", AURORA_POLKIT_SOCKET);
    bool ok = false; bool listing = !strncmp(line, "ACTIONS", 7);
    if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, line, strlen(line)) == (ssize_t)strlen(line)) {
        size_t used = 0; struct pollfd p = {s, POLLIN, 0};   /* one request per connection; a wrong password costs 2 s */
        while (used < size - 1 && poll(&p, 1, 15000) > 0) {
            ssize_t n = read(s, reply + used, size - 1 - used); if (n <= 0) break;
            used += (size_t)n; reply[used] = 0;
            if (listing ? strstr(reply, "END\n") != NULL : strchr(reply, '\n') != NULL) break;
        }
        ok = used > 0;
    }
    close(s);
    if (!ok) reply[0] = 0; else if (!listing) reply[strcspn(reply, "\n")] = 0;
    return ok;
}
bool aurora_authz_available(void) { char reply[64]; char line[64]; snprintf(line, sizeof(line), "QUERY %u org.nexus.policy.query\n", (unsigned)getuid()); return aurora_authz_request(line, reply, sizeof(reply)) && !strcmp(reply, "AUTHORIZED"); }
bool aurora_authz_known(const char* action) {
    char reply[4096]; if (!aurora_authz_request("ACTIONS\n", reply, sizeof(reply))) return false;
    for (char* save = NULL, *l = strtok_r(reply, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) { size_t n = strlen(action); if (!strncmp(l, action, n) && l[n] == ' ') return true; }
    return false;
}

/* ---------------------------------------------------------------- the dialog */
static const struct { const char* action; const char* what; } WHAT[] = {
    {AURORA_ACTION_ACCOUNTS, "change user accounts"}, {AURORA_ACTION_EXEC, "run a program as an administrator"},
    {"org.nexus.network.configure", "change the network settings"}, {"org.nexus.network.vpn", "connect or disconnect a VPN"},
    {"org.nexus.settings.datetime", "set the date and time"}, {"org.nexus.settings.hostname", "change the computer's name"},
    {"org.nexus.disks.manage", "manage disks (erase, check, encrypt)"},
    /* desk3b: nexus-diskd's udisks2 actions */
    {"org.freedesktop.udisks2.modify-device", "erase or change a removable drive"}, {"org.freedesktop.udisks2.modify-device-system", "erase or change an internal disk"},
    {"org.freedesktop.udisks2.filesystem-mount", "mount a removable drive"}, {"org.freedesktop.udisks2.filesystem-mount-system", "mount an internal disk"},
    {"org.freedesktop.udisks2.filesystem-unmount-others", "unmount a volume another user mounted"},
    {"org.freedesktop.udisks2.eject-media", "eject a drive"}, {"org.freedesktop.udisks2.eject-media-system", "eject an internal drive"},
    {"org.freedesktop.udisks2.power-off-drive", "power off a drive"}, {"org.freedesktop.udisks2.power-off-drive-system", "power off an internal drive"},
    {"org.freedesktop.udisks2.encrypted-unlock", "unlock an encrypted drive"}, {"org.freedesktop.udisks2.encrypted-unlock-system", "unlock an encrypted internal disk"},
    {"org.freedesktop.udisks2.encrypted-lock-others", "lock a volume another user unlocked"}, {"org.nexus.disks.health", "read a disk's health data"},
};
static char action[128], app_name[96], what[160], who[160], status_line[160], **program;
static struct ui_edit typed; static int failures, pass_fd = -1;
static bool cancel_focus, bad; static const char* account = "";
static time_t locked_until;
static pid_t checker = -1; static int checker_pipe = -1;   /* a CHECK runs in a child: the window keeps drawing */

static void wipe(void) { explicit_bzero(&typed, sizeof(typed)); }
static void leave(int code, const char* why) {
    wipe(); printf("[64] AURORA AUTH %s action=%s\n", why, action); fflush(stdout); exit(code);
}
static int run_program(const char* password) {   /* PROGRAM through pkexec, the password on $PKEXEC_PASSFD */
    int p[2]; if (pipe(p)) return 126;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return 126; }
    if (!pid) {
        close(p[1]); char fd[16]; snprintf(fd, sizeof(fd), "%d", p[0]); setenv("PKEXEC_PASSFD", fd, 1);
        int n = 0; while (program[n]) n++;
        char** argv = calloc((size_t)n + 2, sizeof(char*)); if (!argv) _exit(126);
        argv[0] = (char*)"pkexec"; for (int i = 0; i < n; i++) argv[i + 1] = program[i];
        execv("/usr/bin/pkexec", argv); _exit(126);
    }
    close(p[0]); size_t length = strlen(password);
    if (write(p[1], password, length) != (ssize_t)length || write(p[1], "\n", 1) != 1) {}
    close(p[1]);
    int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 126;
}
static void authorized(const char* password) {
    if (pass_fd >= 0) { size_t n = strlen(password); if (write(pass_fd, password, n) != (ssize_t)n || write(pass_fd, "\n", 1) != 1) {} close(pass_fd); pass_fd = -1; }
    printf("[64] AURORA AUTH AUTHORIZED action=%s\n", action); fflush(stdout);
    int code = program ? run_program(password) : 0;
    if (program) { printf("[64] AURORA AUTH PROGRAM status=%d\n", code); fflush(stdout); }
    wipe(); exit(code);
}
static void submit(void) {
    if (checker > 0 || !typed.text[0] || time(NULL) < locked_until) return;
    if (strlen(typed.text) > 255) { wipe(); return; }
    int p[2]; if (pipe2(p, O_CLOEXEC)) return;
    char line[512]; snprintf(line, sizeof(line), "CHECK %u %s %s\n", (unsigned)getuid(), action, typed.text);
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); explicit_bzero(line, sizeof(line)); return; }
    if (!pid) {
        close(p[0]); char reply[128]; if (!aurora_authz_request(line, reply, sizeof(reply))) strcpy(reply, "UNREACHABLE");
        if (write(p[1], reply, strlen(reply)) < 0) {} _exit(0);
    }
    explicit_bzero(line, sizeof(line)); close(p[1]); checker = pid; checker_pipe = p[0];
    fcntl(checker_pipe, F_SETFL, O_NONBLOCK); bad = false; snprintf(status_line, sizeof(status_line), "Checking...");
}
static bool tick(void) {
    static bool sealed; if (!sealed) { sealed = true; prctl(PR_SET_DUMPABLE, 0); }   /* connected (Aurora checked it, aurora_sak.h): no ptrace from here on */
    static time_t shown; bool redraw = false; time_t now = time(NULL);
    if (locked_until && now != shown) { shown = now; redraw = true;
        if (now >= locked_until) { locked_until = 0; bad = false; snprintf(status_line, sizeof(status_line), "You can try again."); }
        else snprintf(status_line, sizeof(status_line), "Too many wrong passwords. Try again in %ld s.", (long)(locked_until - now)); }
    if (checker <= 0) return redraw;
    char reply[128]; ssize_t n = read(checker_pipe, reply, sizeof(reply) - 1);
    if (n < 0 && errno == EAGAIN) return redraw;
    reply[n > 0 ? n : 0] = 0; close(checker_pipe); checker_pipe = -1; waitpid(checker, NULL, 0); checker = -1;
    if (!strcmp(reply, "AUTHORIZED")) { char password[256]; snprintf(password, sizeof(password), "%.255s", typed.text); authorized(password); }
    wipe(); bad = true;
    if (!strcmp(reply, "DENIED throttled")) {
        locked_until = now + LOCKOUT_S; printf("[64] AURORA AUTH LOCKED action=%s\n", action); fflush(stdout);
        snprintf(status_line, sizeof(status_line), "Too many wrong passwords. Try again in %d s.", LOCKOUT_S);
    } else if (!strncmp(reply, "DENIED", 6)) {
        failures++; printf("[64] AURORA AUTH WRONG attempt=%d reply=%s\n", failures, reply); fflush(stdout);
        if (failures >= TRIES) { locked_until = now + LOCKOUT_S; snprintf(status_line, sizeof(status_line), "Too many wrong passwords. Try again in %d s.", LOCKOUT_S); }
        else snprintf(status_line, sizeof(status_line), "Wrong password. %d %s left.", TRIES - failures, TRIES - failures == 1 ? "try" : "tries");
    } else snprintf(status_line, sizeof(status_line), "The authorization service did not answer.");
    return true;
}
enum { PASSWORD = 1, CANCEL, OK };
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (sym == XKB_KEY_Escape) leave(1, "CANCELLED");
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) { cancel_focus = !cancel_focus; return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (cancel_focus) leave(1, "CANCELLED"); submit(); return true; }
    if (checker > 0 || time(NULL) < locked_until) return true;
    cancel_focus = false; if (ui_edit_key(&typed, sym, mods, utf8) && status_line[0] && failures < TRIES) { status_line[0] = 0; bad = false; }
    return true;
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y);
    switch (UI_KIND(hit)) {
    case PASSWORD: cancel_focus = false; if (checker <= 0 && !locked_until) ui_edit_click(&typed, hit, x); break;
    case CANCEL: leave(1, "CANCELLED"); break;
    case OK: submit(); break;
    }
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); char line[300]; bool blocked = checker > 0 || locked_until;
    int x = 28, cw = w - 56, y = 56; ui_grad(x, y, 52, 52, 13, 0x5E8BFF, 0x3557D8); ui_glyph(G_SHIELD, x + 11, y + 11, 30, 0xFFFFFF);
    snprintf(line, sizeof(line), "%s wants to %s", app_name, what); int text = ui_para(x + 70, y, cw - 70, line, 16, 22, UI_TEXT, 4); ui_txt_fit(x + 70, text + 9, cw - 70, action, 11, 0, UI_FAINT); y = text + 22 > y + 52 ? text + 34 : y + 66;
    ui_avatar_letter(x, y, 34, account); ui_para(x + 46, y, cw - 46, who, 13, 18, UI_SUB, 2); y += 48;
    ui_entry(UI_ID(PASSWORD, 0), x, y, cw, 36, &typed, !cancel_focus && !blocked, "Password", G_LOCK, UI_SECRET); if (bad) ui_stroke_color(x, y, cw, 36, 8, UI_RED, 200); y += 46;
    if (status_line[0]) { if (bad) ui_glyph(G_WARN, x + 2, y + 1, 15, UI_RED); ui_txt_fit(x + (bad ? 24 : 2), y + 9, cw - 24, status_line, 13, 0, bad ? 0xFF7B72 : UI_SUB); }
    int by = h - 56; ui_hair(0, by - 14, w); ui_glyph(G_KEYBOARD, x, by + 9, 16, UI_FAINT); ui_txt_fit(x + 24, by + 17, cw - 250, "Super+Esc: is it genuine?", 12, 0, UI_FAINT);
    ui_button(UI_ID(CANCEL, 0), w - 28 - 218, by, 100, 34, "Cancel", 0, 0); if (cancel_focus) ui_stroke_color(w - 28 - 218, by, 100, 34, 8, ui_accent, 255);
    ui_button(UI_ID(OK, 0), w - 28 - 110, by, 110, 34, checker > 0 ? "Checking..." : "Allow", 0, UI_PRIMARY | (blocked || !typed.text[0] ? UI_OFF : 0));
}
static bool closed(void) { leave(1, "CANCELLED"); return true; }
int aurora_authdialog_main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 3 || argv[2][0] == '-') { fprintf(stderr, "usage: aurora-app authenticate ACTION [--app NAME] [--description TEXT] [--passfd N] [-- PROGRAM ARG...]\n"); exit(2); }
    snprintf(action, sizeof(action), "%s", argv[2]);
    for (const char* p = action; *p; p++) if (!(*p == '.' || *p == '-' || *p == '_' || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) { fprintf(stderr, "aurora-app authenticate: bad action\n"); exit(2); }
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--") && i + 1 < argc) { program = argv + i + 1; break; }
        if (i + 1 >= argc) { fprintf(stderr, "aurora-app authenticate: %s needs a value\n", argv[i]); exit(2); }
        if (!strcmp(argv[i], "--app")) snprintf(app_name, sizeof(app_name), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--description")) snprintf(what, sizeof(what), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--passfd")) { char* end; long fd = strtol(argv[++i], &end, 10); if (*end || fd < 3 || fd > 1024 || fcntl((int)fd, F_GETFD) < 0) { fprintf(stderr, "aurora-app authenticate: bad --passfd\n"); exit(2); } pass_fd = (int)fd; }
        else { fprintf(stderr, "aurora-app authenticate: unknown option %s\n", argv[i]); exit(2); }
    }
    if (!app_name[0]) {   /* the requesting program: the parent's name */
        char path[64], name[64] = ""; snprintf(path, sizeof(path), "/proc/%d/comm", (int)getppid()); FILE* f = fopen(path, "re");
        if (f) { if (fgets(name, sizeof(name), f)) name[strcspn(name, "\n")] = 0; fclose(f); }
        snprintf(app_name, sizeof(app_name), "%s", name[0] ? name : "An application");
    }
    for (char* p = app_name; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
    for (char* p = what; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
    if (!what[0]) { snprintf(what, sizeof(what), "perform %s", action); for (size_t i = 0; i < sizeof(WHAT) / sizeof(*WHAT); i++) if (!strcmp(WHAT[i].action, action)) snprintf(what, sizeof(what), "%s", WHAT[i].what); }
    char line[256], reply[128]; snprintf(line, sizeof(line), "QUERY %u %s\n", (unsigned)getuid(), action);
    if (!aurora_authz_request(line, reply, sizeof(reply))) leave(2, "UNAVAILABLE");
    if (!strcmp(reply, "AUTHORIZED")) { printf("[64] AURORA AUTH NO-DIALOG action=%s\n", action); fflush(stdout); authorized(""); }
    if (strcmp(reply, "CHALLENGE")) { printf("[64] AURORA AUTH DENIED action=%s reply=%s\n", action, reply); fflush(stdout); exit(!strcmp(reply, "DENIED throttled") ? 4 : 3); }
    struct aurora_user me; bool known = aurora_user_by_uid((unsigned)getuid(), &me);
    static char full[80]; snprintf(full, sizeof(full), "%s", known && me.gecos[0] ? me.gecos : known ? me.name : "?"); account = full;
    if (!known) snprintf(who, sizeof(who), "Type the password of this account to allow it.");
    else if (!strcmp(full, me.name)) snprintf(who, sizeof(who), "Type the password of %s%s to allow it.", me.name, me.admin ? ", an administrator," : "");
    else snprintf(who, sizeof(who), "Type the password of %s (%s)%s to allow it.", full, me.name, me.admin ? ", an administrator," : "");
    printf("[64] AURORA AUTH DIALOG action=%s app=%s user=%s\n", action, app_name, known ? me.name : "?"); fflush(stdout);
    static const struct app_hooks hooks = {.key = key, .tick = tick, .tick_ms = 50, .close = closed, .cleanup = wipe};
    int id = window_create("Authentication Required", 0, 0, 60, 20, draw, NULL); if (id < 0) return id;
    app_size(500, 330, 420, 320); app_unified(40); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
