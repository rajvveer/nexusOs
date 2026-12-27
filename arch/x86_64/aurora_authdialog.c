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
#include "aurora_authtext.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "privileged.h"
#include "../../kernel/window.h"

#define TRIES 5            /* the account helper's tally (aurora_auth.c / nexus-auth) */
#define LOCKOUT_S 60       /* how long the dialog refuses input after the broker reports the lockout */
#define COMMAND_ROWS 10    /* a command that needs more is refused: nobody allows what cannot be seen */

/* ---------------------------------------------------------------- the broker */
bool aurora_authz_request(const char* line, char* reply, size_t size) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", AURORA_POLKIT_SOCKET);
    bool ok = false; bool listing = !strncmp(line, "ACTIONS", 7);
    if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && root_peer(s) && send(s, line, strlen(line), MSG_NOSIGNAL) == (ssize_t)strlen(line)) {   /* (a CHECK carries the password: for root's broker only) */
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
static struct auth_request ask; static const char* const action = ask.action;
/* What the window says. sentence and command are made from the request; says is the starter's text, and only a quote. */
static char app_name[64], sentence[300], command[1200], says[200], who[200], status_line[160];
static char fresh[256];    /* the new password of an account operation */
static char subject[32];   /* uid:pid, for the broker: whom an authorization is remembered for */
static struct ui_edit typed; static int failures;
static bool cancel_focus, bad, empty_ok, fits, whole; static const char* account = "";   /* fits: all of it has room in a window; whole: and this one shows it */
static time_t locked_until;
static pid_t checker = -1; static int checker_pipe = -1;   /* a CHECK runs in a child: the window keeps drawing */

static void wipe(void) { explicit_bzero(&typed, sizeof(typed)); }
static void done(int code) { wipe(); explicit_bzero(fresh, sizeof(fresh)); fflush(stdout); exit(code); }
static void leave(int code, const char* why) { printf("[64] AURORA AUTH %s action=%s\n", why, action); done(code); }
static void refuse(const char* why) { fprintf(stderr, "aurora-app authenticate: %s\n", why); printf("[64] AURORA AUTH REFUSED why=%s\n", why); done(2); }
/* The account helper with the operation that the window names; it checks the caller's password itself. Its answer in the
 * broker's words: AUTHORIZED (and done), DENIED ..., REFUSED, FAILED <its code>. */
static void change_account(const char* password, char* reply, size_t size) {
    int in[2]; snprintf(reply, size, "FAILED %d", AURORA_AUTH_UNAVAILABLE); if (pipe2(in, O_CLOEXEC)) return;
    pid_t pid = fork();
    if (!pid) {
        char* args[8] = {(char*)"nexus-auth"}; for (int i = 0; i < ask.accounts && i < 6; i++) args[i + 1] = (char*)ask.account[i];
        char* environment[] = {NULL}; if (dup2(in[0], 0) == 0) execve(AURORA_HELPER, args, environment);
        _exit(AURORA_AUTH_UNAVAILABLE);
    }
    char lines[600]; int n = snprintf(lines, sizeof(lines), "%s\n%s\n", password, fresh); close(in[0]);
    if (pid > 0 && write(in[1], lines, (size_t)n) != n) {}   /* (then it reads a wrong password, or none) */
    explicit_bzero(lines, sizeof(lines)); close(in[1]); int code = child_status(pid);
    if (code == AURORA_AUTH_OK) snprintf(reply, size, "AUTHORIZED");
    else if (code == AURORA_AUTH_WRONG) snprintf(reply, size, "DENIED wrong-password");
    else if (code == AURORA_AUTH_THROTTLED) snprintf(reply, size, "DENIED throttled");
    else if (code == AURORA_AUTH_DENIED) snprintf(reply, size, "REFUSED");
    else if (code > 0 && code < AURORA_AUTH_THROTTLED) snprintf(reply, size, "FAILED %d", code);
}
static void account_done(const char* reply) {   /* leaves unless the password was wrong */
    int code = AURORA_AUTH_OK; if (!strcmp(reply, "AUTHORIZED")) {} else if (sscanf(reply, "FAILED %d", &code) != 1 && strcmp(reply, "REFUSED")) return;
    printf("[64] AURORA AUTH ACCOUNT op=%s -> %s\n", ask.account[0], reply); if (!strcmp(reply, "REFUSED")) leave(3, "DENIED"); if (!code) leave(0, "AUTHORIZED"); done(AURORA_AUTH_HELPER_FAILED + code);
}
static int run_program(const char* password) {   /* PROGRAM through pkexec, the password on $PKEXEC_PASSFD */
    int p[2]; if (pipe(p)) return 126;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return 126; }
    if (!pid) {
        close(p[1]); char fd[16]; snprintf(fd, sizeof(fd), "%d", p[0]); setenv("PKEXEC_PASSFD", fd, 1);
        char* argv[AUTH_ARGS_MAX + 2] = {(char*)"pkexec"}; for (int i = 0; i < ask.programs; i++) argv[i + 1] = (char*)ask.program[i];
        execv("/usr/bin/pkexec", argv); _exit(126);
    }
    close(p[0]); size_t length = strlen(password);
    if (write(p[1], password, length) != (ssize_t)length || write(p[1], "\n", 1) != 1) {}
    close(p[1]);
    int status = child_status(pid); return status < 0 ? 126 : status;
}
static void authorized(const char* password) {
    if (ask.pass_fd >= 0) { size_t n = strlen(password); if (write(ask.pass_fd, password, n) != (ssize_t)n || write(ask.pass_fd, "\n", 1) != 1) {} close(ask.pass_fd); ask.pass_fd = -1; }
    printf("[64] AURORA AUTH AUTHORIZED action=%s\n", action); fflush(stdout);
    int code = ask.program ? run_program(password) : 0;
    if (ask.program) printf("[64] AURORA AUTH PROGRAM status=%d\n", code);
    done(code);
}
static void submit(void) {
    if (checker > 0 || (!typed.text[0] && !empty_ok) || !whole || time(NULL) < locked_until) return;
    if (strlen(typed.text) > 255) { wipe(); return; }
    int p[2]; if (pipe2(p, O_CLOEXEC)) return;
    char line[512]; snprintf(line, sizeof(line), "CHECK %s %s %s\n", subject, action, typed.text);
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); explicit_bzero(line, sizeof(line)); return; }
    if (!pid) {
        close(p[0]); char reply[128]; if (ask.account) change_account(typed.text, reply, sizeof(reply)); else if (!aurora_authz_request(line, reply, sizeof(reply))) strcpy(reply, "UNREACHABLE");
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
    if (ask.account) account_done(reply);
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
static bool cancel(void) { if (checker > 0 && ask.account) return false; leave(1, "CANCELLED"); return true; }   /* (the account helper is at work: its answer is a moment away, and "cancelled" would not be true) */
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (sym == XKB_KEY_Escape) return cancel();
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) { cancel_focus = !cancel_focus; return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (cancel_focus) cancel(); else submit(); return true; }
    if (checker > 0 || time(NULL) < locked_until) return true;
    cancel_focus = false; if (ui_edit_key(&typed, sym, mods, utf8) && status_line[0] && failures < TRIES) { status_line[0] = 0; bad = false; }
    return true;
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y);
    switch (UI_KIND(hit)) {
    case PASSWORD: cancel_focus = false; if (checker <= 0 && !locked_until) ui_edit_click(&typed, hit, x); break;
    case CANCEL: cancel(); break;
    case OK: submit(); break;
    }
}
/* Text broken into rows that are at most w wide, at a blank where a word fits into a row: that blank is not drawn. cut: the
 * row ends inside a word. false: it needs more than most rows. */
struct rows { int n; struct { int at, length; bool cut; } row[COMMAND_ROWS]; };
static bool wrap(struct rows* r, const char* text, int px, int w, int most) {
    r->n = 0;
    for (const char* s = text; *s;) {
        if (r->n == most) return false;
        int rest = (int)strlen(s), take = 0;
        if (ui_txt_wn(s, rest, px, 0) <= w) take = rest;
        else for (int i = 1; i < rest; i++) if (s[i] == ' ') { if (ui_txt_wn(s, i, px, 0) > w) break; take = i; }
        if (!take) { take = 1; while (take < rest && ui_txt_wn(s, take + 1, px, 0) <= w) take++; while (take > 1 && ((unsigned char)s[take] & 0xC0) == 0x80) take--; }
        r->row[r->n].at = (int)(s - text); r->row[r->n].length = take; s += take; r->row[r->n++].cut = *s && *s != ' '; if (*s == ' ') s++;
    }
    return true;
}
/* The window from the top down; returns the height it needs. show false: only measured (also before there is a window). */
static int lay_out(int w, bool show) {
    int x = 28, cw = w - 56, y = 56; struct rows r; bool blocked = checker > 0 || locked_until;
    fits = wrap(&r, sentence, 16, cw - 70, 5); int text = y + r.n * 22;
    if (show) { ui_grad(x, y, 52, 52, 13, 0x5E8BFF, 0x3557D8); ui_glyph(G_SHIELD, x + 11, y + 11, 30, 0xFFFFFF); ui_para(x + 70, y, cw - 70, sentence, 16, 22, UI_TEXT, r.n); ui_txt_fit(x + 70, text + 9, cw - 70, action, 11, 0, UI_FAINT); }
    y = text + 34 > 122 ? text + 34 : 122;
    if (command[0]) {   /* every byte of it, or no permission */
        if (!wrap(&r, command, 13, cw - 24, COMMAND_ROWS)) fits = false;
        if (show) { ui_box(x, y, cw, r.n * 18 + 18, 8, UI_FIELD); for (int i = 0; i < r.n; i++) { char row[600]; snprintf(row, sizeof(row), "%.*s", r.row[i].length, command + r.row[i].at); ui_txt(x + 12, y + 18 + i * 18, row, 13, 0, UI_TEXT);
            if (r.row[i].cut) ui_glyph(G_RIGHT, x + cw - 12, y + 13 + i * 18, 11, UI_ORANGE); } }   /* the word goes on in the next row: `a b` and `ab` must not look alike there */
        y += r.n * 18 + 30;
    }
    if (says[0]) { wrap(&r, says, 13, cw, 2); if (show) ui_para(x, y, cw, says, 13, 18, UI_SUB, r.n); y += r.n * 18 + 12; }
    if (show) { ui_avatar_letter(x, y, 34, account); ui_para(x + 46, y, cw - 46, who, 13, 18, UI_SUB, 2); } y += 48;
    if (show) { ui_entry(UI_ID(PASSWORD, 0), x, y, cw, 36, &typed, !cancel_focus && !blocked, "Password", G_LOCK, UI_SECRET); if (bad) ui_stroke_color(x, y, cw, 36, 8, UI_RED, 200); } y += 46;
    const char* line = whole ? status_line : fits ? "Make this window larger to see all of it." : "This is too long to be shown, so it cannot be allowed.";
    if (show && line[0]) { if (bad) ui_glyph(G_WARN, x + 2, y + 1, 15, UI_RED); ui_txt_fit(x + (bad ? 24 : 2), y + 9, cw - 24, line, 13, 0, bad ? 0xFF7B72 : UI_SUB); }
    return y + 98;
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); bool blocked = checker > 0 || locked_until;
    int x = 28, cw = w - 56, need = lay_out(w, false); whole = fits && need <= h; if (need > h) app_resize(w, need);   /* (not when it is maximized or tiled) */
    lay_out(w, true);
    int by = h - 56; ui_hair(0, by - 14, w); ui_glyph(G_KEYBOARD, x, by + 9, 16, UI_FAINT); ui_txt_fit(x + 24, by + 17, cw - 250, "Super+Esc: is it genuine?", 12, 0, UI_FAINT);
    ui_button(UI_ID(CANCEL, 0), w - 28 - 218, by, 100, 34, "Cancel", 0, 0); if (cancel_focus) ui_stroke_color(w - 28 - 218, by, 100, 34, 8, ui_accent, 255);
    ui_button(UI_ID(OK, 0), w - 28 - 110, by, 110, 34, checker > 0 ? "Checking..." : "Allow", 0, UI_PRIMARY | (blocked || !whole || (!typed.text[0] && !empty_ok) ? UI_OFF : 0));
}
/* The password may go to fd: the socketpair of the program that started this dialog, and that program is root's. Not a
 * connection to one of root's services, for a service may send back what it cannot understand, and one that adopts
 * orphans (nexusd) is the parent of programs it never started. A connection has the listener's name on one of its two
 * ends, a socketpair has none. */
static bool root_starter(int fd) {
    struct ucred peer = {0}; socklen_t size = sizeof(peer); struct sockaddr_un name = {0}; socklen_t length = sizeof(name);
    if (getsockname(fd, (struct sockaddr*)&name, &length) || name.sun_family != AF_UNIX || length != sizeof(sa_family_t)) return false;
    length = sizeof(name); if (getpeername(fd, (struct sockaddr*)&name, &length) || length != sizeof(sa_family_t)) return false;
    return root_peer(fd) && !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && peer.pid == getppid();
}
/* Any program of the user can start this dialog, and the libraries it is made of listen to the environment: WAYLAND_DEBUG
 * has every key that is typed here written to the starter's stderr, others choose fonts, key maps and modules. Only where
 * Aurora is stays, the language, and the tests' trace (it never holds a password). false: no memory. */
static bool own_environment(void) {
    static const char* const kept[] = {"XDG_RUNTIME_DIR", "WAYLAND_DISPLAY", "LANG", "LC_ALL", "LC_CTYPE", "AURORA_UI_TRACE"};
    enum { KEPT = sizeof(kept) / sizeof(*kept) }; char* value[KEPT]; bool good = true;
    for (int i = 0; i < KEPT; i++) { const char* v = getenv(kept[i]); value[i] = v ? strdup(v) : NULL; if (v && !value[i]) good = false; }
    if (clearenv()) good = false;
    for (int i = 0; i < KEPT; i++) if (value[i]) { if (setenv(kept[i], value[i], 1)) good = false; free(value[i]); }
    return good;
}
static bool read_fresh(int fd) {   /* the new password: one line */
    size_t used = 0; ssize_t n; while (used < sizeof(fresh) - 1 && ((n = read(fd, fresh + used, sizeof(fresh) - 1 - used)) > 0 || (n < 0 && errno == EINTR))) if (n > 0) used += (size_t)n;
    close(fd); fresh[used] = 0; char* end = strchr(fresh, '\n'); if (!end || end == fresh) return false;
    *end = 0; return true;
}
int aurora_authdialog_main(int argc, char** argv) {
    pid_t starter = getppid();
    signal(SIGPIPE, SIG_IGN); signal(SIGCHLD, SIG_DFL);   /* (ignored, as some starters leave it, a child has no status) */
    unsetenv("WAYLAND_DEBUG");   /* libwayland would write every key that is typed here to the starter's stderr */
    const char* wrong = auth_parse(argc, (const char* const*)argv, &ask);
    if (!wrong && !own_environment()) wrong = "no memory";
    if (!wrong && ask.pass_fd >= 0 && !root_starter(ask.pass_fd)) wrong = "--passfd is for root's own services";
    if (!wrong && ask.new_fd >= 0 && !read_fresh(ask.new_fd)) wrong = "--newpass gave no password";
    if (!wrong && ask.program && !auth_command_text(ask.program, ask.programs, command, sizeof(command))) wrong = "the command is too long to be shown";
    if (wrong) refuse(wrong);
    if (ask.pass_fd < 0 && starter > 1) snprintf(subject, sizeof(subject), "%u:%d", (unsigned)getuid(), (int)starter);
    else snprintf(subject, sizeof(subject), "%u", (unsigned)getuid());   /* (a service of root asks for its client itself) */
    snprintf(app_name, sizeof(app_name), "%s", ask.app);
    if (!app_name[0]) {   /* the requesting program: the parent's name */
        char path[64], name[64] = ""; snprintf(path, sizeof(path), "/proc/%d/comm", (int)getppid()); FILE* f = fopen(path, "re");
        if (f) { if (fgets(name, sizeof(name), f)) name[strcspn(name, "\n")] = 0; fclose(f); }
        auth_clean(app_name, sizeof(app_name), name[0] ? name : "An application", 40); auth_quotable(app_name);
    }
    /* The sentence: from the request itself; from the starter only when that is one of root's services. */
    char what[200], words[180] = ""; if (ask.description) auth_clean(words, sizeof(words), ask.description, 160);
    if (ask.account) auth_account_text(ask.account, ask.accounts, what, sizeof(what)); else if (ask.pass_fd >= 0 && words[0]) snprintf(what, sizeof(what), "%s", words); else auth_action_text(action, what, sizeof(what));
    snprintf(sentence, sizeof(sentence), "\"%s\" wants to %s%s", app_name, what, ask.program ? ":" : "");   /* (the name is the starter's choice too: a quote) */
    if (words[0] && strcmp(words, what)) for (size_t most = 110; most; most -= 10) {   /* as much of it as two rows hold together with the closing mark */
        struct rows r; auth_clean(words, sizeof(words), ask.description, most); auth_quotable(words);
        snprintf(says, sizeof(says), "\"%s\" says: \"%s\"", app_name, words); if (wrap(&r, says, 13, 500 - 56, 2)) break;
        says[0] = 0;
    }
    int height = lay_out(500, false); if (!fits) refuse("the command is too long to be shown");
    struct aurora_user me; bool known = aurora_user_by_uid((unsigned)getuid(), &me), own = ask.account && known && !strcmp(ask.account[0], "passwd") && !strcmp(ask.account[1], me.name);
    char line[256], reply[128]; snprintf(line, sizeof(line), "QUERY %s %s\n", subject, action); bool asked = aurora_authz_request(line, reply, sizeof(reply));
    if (!asked && !ask.account) leave(2, "UNAVAILABLE");
    /* Changing one's own password goes to nexus-auth. It alone can accept a blank current password for initial setup. */
    if (!asked || (own && (!me.admin || !strcmp(reply, "DENIED password-required")))) { snprintf(reply, sizeof(reply), "CHALLENGE"); empty_ok = own; }
    if (!strcmp(reply, "AUTHORIZED")) {
        printf("[64] AURORA AUTH NO-DIALOG action=%s\n", action); fflush(stdout); if (!ask.account) authorized("");
        change_account("", reply, sizeof(reply)); account_done(reply); leave(3, "DENIED");
    }
    if (strcmp(reply, "CHALLENGE")) { printf("[64] AURORA AUTH DENIED action=%s reply=%s\n", action, reply); done(!strcmp(reply, "DENIED throttled") ? 4 : 3); }
    static char full[80]; snprintf(full, sizeof(full), "%s", known && me.gecos[0] ? me.gecos : known ? me.name : "?"); account = full;
    if (!known) snprintf(who, sizeof(who), "Type the password of this account to allow it.");
    else if (!strcmp(full, me.name)) snprintf(who, sizeof(who), "Type the password of %s%s to allow it.", me.name, me.admin ? ", an administrator," : "");
    else snprintf(who, sizeof(who), "Type the password of %s (%s)%s to allow it.", full, me.name, me.admin ? ", an administrator," : "");
    if (empty_ok) strncat(who, " Leave it empty if there is none.", sizeof(who) - strlen(who) - 1);
    printf("[64] AURORA AUTH DIALOG action=%s app=%s user=%s\n[64] AURORA AUTH ASKS %s%s%s\n", action, app_name, known ? me.name : "?", sentence, command[0] ? " " : "", command);
    if (says[0]) printf("[64] AURORA AUTH QUOTE %s\n", says);
    fflush(stdout);
    static const struct app_hooks hooks = {.key = key, .tick = tick, .tick_ms = 50, .close = cancel, .cleanup = wipe};
    int id = window_create("Authentication Required", 0, 0, 60, 20, draw, NULL); if (id < 0) return id;
    if (height < 330) height = 330;
    app_size(500, height, 500, height); app_unified(40); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
