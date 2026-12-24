/* Settings > Users: the accounts (/etc/passwd: uid 1000 and up), their password and administrator state, adding and
 * deleting accounts, changing passwords, and the login options (automatic login, lock after idle time, lock before
 * sleep: AURORA_LOGIN_CONF, re-read by the desktop through "reload-login"). Account changes go through the helper
 * /usr/libexec/nexus-auth (set-user-ID root on ext4 roots): on a FAT root /etc cannot be written and the page says so.
 * With the authorization broker running (nexus-polkitd, aurora_authdialog.h) adding, deleting and promoting accounts
 * first asks it through the authentication dialog (action org.nexus.accounts.manage, else pkexec's action): the forms
 * then have no "Your password" field; the password the dialog verified is handed to nexus-auth, which checks it too. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_auth.h"
#include "aurora_authdialog.h"
#include "aurora_settings.h"
#include "aurora_ui.h"

#define USERS 16
static struct aurora_user users[USERS]; static int count, selected;
static struct aurora_login_conf conf;
static bool writable, helper, agent;   /* agent: the broker answers, admin actions go through the dialog */
static const char* agent_action = AURORA_ACTION_ACCOUNTS;
static pid_t agent_pid = -1; static int agent_fd = -1; static char agent_reply[256]; static size_t agent_used; static bool agent_done;
enum { FORM_NONE, FORM_PASSWORD, FORM_ADD, FORM_ADMIN, FORM_DELETE };
static int form, field;              /* the open form and its focused field */
static int form_fields(void) { return form == FORM_PASSWORD ? 3 : form == FORM_ADD ? (agent ? 3 : 4) : form == FORM_NONE ? 0 : agent ? 0 : 1; }
static struct ui_edit inputs[4];     /* password: current, new, confirm | add: full name, account, password, your password */
static bool add_admin;
enum { USER = 1, PASSWORD, ADMIN, DELETE, ADD, AUTOLOGIN, LOCK, SLEEP, FIELD, FORM_OK, FORM_CANCEL, FORM_IS_ADMIN };
struct rect { int x, y, w, h; };
static struct rect hit_password, hit_add, hit_autologin, hit_lock_after, hit_sleep, hit_fields[4], hit_ok;
static const int LOCK_AFTER[4] = {0, 60, 300, 900};

static void clear_inputs(void) { explicit_bzero(inputs, sizeof(inputs)); field = 0; }
static void load(void) {
    count = aurora_users(users, USERS, false); if (selected >= count) selected = 0;
    aurora_login_conf(&conf);
    helper = !access(AURORA_HELPER, X_OK); writable = false;
    if (helper) {   /* "posix=1 writable=1": an ext4 root and a set-user-ID helper */
        int out[2]; if (!pipe2(out, O_CLOEXEC)) {
            pid_t pid = fork();
            if (!pid) { dup2(out[1], 1); execl(AURORA_HELPER, "nexus-auth", "status", (char*)NULL); _exit(127); }
            close(out[1]); char text[128] = ""; ssize_t n = pid > 0 ? read(out[0], text, sizeof(text) - 1) : -1; close(out[0]);
            if (pid > 0) waitpid(pid, NULL, 0);
            if (n > 0) { text[n] = 0; writable = strstr(text, "writable=1") != NULL; }
        }
    }
    agent = writable && aurora_authz_available();
    if (agent) agent_action = aurora_authz_known(AURORA_ACTION_ACCOUNTS) ? AURORA_ACTION_ACCOUNTS : AURORA_ACTION_EXEC;
    printf("[64] SETTINGS USERS count=%d writable=%d helper=%d autologin=%d lock_after=%d agent=%d\n", count, writable, helper, conf.autologin, conf.lock_after, agent); fflush(stdout);
    settings_redraw();
}
/* Run the helper with stdin lines; its status (AURORA_AUTH_*) and first output line. */
static int run_helper(const char* const* argv, const char* const* lines, int line_count, char* output, size_t size) {
    output[0] = 0; if (!helper) return AURORA_AUTH_UNAVAILABLE;
    int in[2], out[2]; if (pipe2(in, O_CLOEXEC)) return AURORA_AUTH_UNAVAILABLE;
    if (pipe2(out, O_CLOEXEC)) { close(in[0]); close(in[1]); return AURORA_AUTH_UNAVAILABLE; }
    pid_t pid = fork();
    if (pid < 0) { close(in[0]); close(in[1]); close(out[0]); close(out[1]); return AURORA_AUTH_UNAVAILABLE; }
    if (!pid) { dup2(in[0], 0); dup2(out[1], 1); execv(AURORA_HELPER, (char* const*)argv); _exit(AURORA_AUTH_UNAVAILABLE); }
    close(in[0]); close(out[1]);
    for (int i = 0; i < line_count; i++) { (void)!write(in[1], lines[i], strlen(lines[i])); (void)!write(in[1], "\n", 1); }
    close(in[1]);
    ssize_t n = read(out[0], output, size - 1); close(out[0]); if (n > 0) { output[n] = 0; output[strcspn(output, "\n")] = 0; }
    int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : AURORA_AUTH_UNAVAILABLE;
}
static void result(const char* what, int code, const char* output) {
    char text[200];
    if (code == AURORA_AUTH_OK) snprintf(text, sizeof(text), "%s", output[0] ? output : what);
    else snprintf(text, sizeof(text), "%s: %s", what, aurora_auth_message(code));
    settings_message(text); printf("[64] SETTINGS USERS %s code=%d\n", what, code); fflush(stdout);
}
static void save_conf(void) {
    if (!aurora_login_conf_save(&conf)) { settings_message("The sign-in options could not be saved."); return; }
    char reply[128]; settings_request("reload-login\n", reply, sizeof(reply));
    printf("[64] SETTINGS LOGIN autologin=%d lock_after=%d lock_on_sleep=%d\n", conf.autologin, conf.lock_after, conf.lock_on_sleep); fflush(stdout);

}
/* The authentication dialog in its own process (aurora-app authenticate): the verified password comes back on a pipe. */
static void begin_auth(const char* description) {
    int p[2]; if (pipe2(p, O_CLOEXEC)) { settings_message("Could not start the authentication dialog."); return; }
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); settings_message("Could not start the authentication dialog."); return; }
    if (!pid) {
        if (dup2(p[1], 3) < 0) _exit(2);
        char* argv[] = {(char*)"aurora-app", (char*)"authenticate", (char*)agent_action, (char*)"--app", (char*)"System Settings",
                        (char*)"--description", (char*)description, (char*)"--passfd", (char*)"3", NULL};
        execv("/proc/self/exe", argv); execv("/bin/aurora-app", argv); _exit(2);
    }
    close(p[1]); agent_fd = p[0]; fcntl(agent_fd, F_SETFL, O_NONBLOCK); agent_pid = pid; agent_used = 0; agent_reply[0] = 0;
    printf("[64] SETTINGS USERS AUTH started action=%s\n", agent_action); fflush(stdout);
}
static void submit(void);
static bool tick(void) {   /* the dialog's verdict */
    if (agent_pid <= 0) return false;
    ssize_t n; while (agent_used < sizeof(agent_reply) - 1 && (n = read(agent_fd, agent_reply + agent_used, sizeof(agent_reply) - 1 - agent_used)) > 0) agent_used += (size_t)n;
    agent_reply[agent_used] = 0;
    int status; if (waitpid(agent_pid, &status, WNOHANG) != agent_pid) return false;
    close(agent_fd); agent_fd = -1; agent_pid = -1;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 2; char* nl = strchr(agent_reply, '\n');
    printf("[64] SETTINGS USERS AUTH result=%d\n", code); fflush(stdout);
    if (code == 0 && nl) {
        *nl = 0; ui_edit_set(form == FORM_ADD ? &inputs[3] : &inputs[0], agent_reply);
        explicit_bzero(agent_reply, sizeof(agent_reply)); agent_done = true; submit(); agent_done = false; return true;
    }
    explicit_bzero(agent_reply, sizeof(agent_reply));
    settings_message(code == 1 ? "Authentication cancelled." : code == 3 ? "You are not allowed to change user accounts (administrators only)." :
                     code == 4 ? "Too many failed attempts: try again later." : "The authorization service is not available.");
    return true;
}
/* NULL when the helper (nexus_auth_user.c valid_name) will accept it. */
static const char* name_problem(const char* name) {
    if (!name[0]) return NULL;
    bool ok = strlen(name) <= 31 && ((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_');
    for (const char* c = name; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-')) ok = false;
    if (!ok) return "Small letters and digits only";
    for (int i = 0; i < count && i < USERS; i++) if (!strcmp(users[i].name, name)) return "Already in use";
    return NULL;
}
static void submit(void) {
    struct aurora_user* u = count ? &users[selected] : NULL; char output[160]; int code;
    for (int i = 0; i < 4; i++) if (strlen(inputs[i].text) > 63) { settings_message("At most 63 characters in a field."); return; }
    if (form == FORM_ADD && !agent_done) {
        if (!inputs[1].text[0] || name_problem(inputs[1].text)) { field = 1; settings_message(inputs[1].text[0] ? "Choose another account name." : "An account name is needed."); return; }
        if (!inputs[2].text[0]) { field = 2; settings_message("A password is needed."); return; }
    }
    if (agent && !agent_done && (form == FORM_ADD || ((form == FORM_ADMIN || form == FORM_DELETE) && u))) {   /* ask the broker first */
        if (agent_pid > 0) return;
        char description[160];
        if (form == FORM_ADD) snprintf(description, sizeof(description), "create the account %.60s", inputs[1].text);
        else if (form == FORM_DELETE) snprintf(description, sizeof(description), "delete the account %s", u->name);
        else snprintf(description, sizeof(description), "%s %s as an administrator", u->admin ? "remove" : "make", u->name);
        begin_auth(description); return;
    }
    if (form == FORM_PASSWORD && u) {
        if (strcmp(inputs[1].text, inputs[2].text)) { settings_message("The new passwords do not match."); return; }
        if (!inputs[1].text[0]) { settings_message("Type a new password."); return; }
        const char* argv[] = {"nexus-auth", "passwd", u->name, NULL}; const char* lines[] = {inputs[0].text, inputs[1].text};
        code = run_helper(argv, lines, 2, output, sizeof(output)); result("Change password", code, output);
    } else if (form == FORM_ADD) {
        const char* argv[] = {"nexus-auth", "useradd", inputs[1].text, inputs[0].text[0] ? inputs[0].text : inputs[1].text, add_admin ? "1" : "0", NULL}; const char* lines[] = {inputs[3].text, inputs[2].text};
        code = run_helper(argv, lines, 2, output, sizeof(output)); result("Add user", code, output);
    } else if ((form == FORM_ADMIN || form == FORM_DELETE) && u) {
        const char* admin_argv[] = {"nexus-auth", "admin", u->name, u->admin ? "0" : "1", NULL}; const char* delete_argv[] = {"nexus-auth", "userdel", u->name, NULL};
        const char* lines[] = {inputs[0].text};
        code = run_helper(form == FORM_ADMIN ? admin_argv : delete_argv, lines, 1, output, sizeof(output));
        result(form == FORM_ADMIN ? "Administrator" : "Delete user", code, output);
    } else return;
    clear_inputs(); if (code == AURORA_AUTH_OK) form = FORM_NONE;
    load();
}
static void enter(void) { form = FORM_NONE; clear_inputs(); load(); }
static void leave(void) { form = FORM_NONE; clear_inputs(); }
static struct rect place(int x, int y, int w, int h) { return (struct rect){x, y, w, h}; }
static const char* shown_name(const struct aurora_user* u) { return u->gecos[0] ? u->gecos : u->name; }
static int draw(int x, int y, int w) {
    y = set_head(x, y, w, "Accounts", NULL); ui_card(x, y, w, count * 62 + 2); struct aurora_user* u = count ? &users[selected] : NULL; int right = x + w - 16;
    for (int i = 0; i < count && i < USERS; i++) {
        const struct aurora_user* a = &users[i]; int id = UI_ID(USER, i); bool on = i == selected && count > 1; ui_hot(id, x, y, w, 62); if (on) ui_tint(x + 4, y + 4, w - 8, 55, 9, ui_accent, 60); else if (ui_over(id) && count > 1) ui_tint(x + 4, y + 4, w - 8, 55, 9, 0xFFFFFF, 12);
        if (i) set_line(x + 46, y, w - 46);
        ui_avatar_letter(x + 16, y + 12, 38, shown_name(a)); char line[120]; snprintf(line, sizeof(line), "%s \xC2\xB7 %s", a->name, a->admin ? "Administrator" : "Standard account");
        const char* state = a->password == AURORA_PW_NONE ? "No password" : a->password == AURORA_PW_LOCKED ? "Locked" : a->uid == getuid() ? "You" : ""; int sw = ui_txt_w(state, 12, 0);
        ui_txt_fit(x + 66, y + 22, w - 100 - sw, shown_name(a), 14, 1, UI_TEXT); ui_txt_fit(x + 66, y + 42, w - 100 - sw, line, 12, 0, UI_SUB); ui_txt_r(right, y + 31, state, 12, 0, a->password == AURORA_PW_NONE ? UI_ORANGE : UI_SUB); y += 62;
    }
    y += 14; int off = writable ? 0 : UI_OFF, bx = x, bw = ui_button_w("Change password", G_LOCK), h = 32; ui_button(UI_ID(PASSWORD, 0), bx, y, bw, h, "Change password", G_LOCK, off); hit_password = place(bx, y, bw, h); bx += bw + 8;
    const char* label = u && u->admin ? "Make standard" : "Make administrator"; bw = ui_button_w(label, 0); if (bx + bw < x + w - 250) { ui_button(UI_ID(ADMIN, 0), bx, y, bw, h, label, 0, off); bx += bw + 8; }
    bw = ui_button_w("Delete", 0); ui_button(UI_ID(DELETE, 0), bx, y, bw, h, "Delete", 0, count > 1 && writable ? UI_DANGER : UI_OFF);
    bw = ui_button_w("Add account", G_PLUS); ui_button(UI_ID(ADD, 0), x + w - bw, y, bw, h, "Add account", G_PLUS, UI_PRIMARY | off); hit_add = place(x + w - bw, y, bw, h); y += h;
    if (!writable) y = set_note(x, y + 12, w, G_LOCK, UI_FAINT, helper ? "This disk has the basic system (FAT32), where accounts cannot be changed. System Upgrade makes it the full one." : "The account helper is not installed on this disk, so accounts cannot be changed.");
    y = set_head(x, y + SET_GAP, w, "Signing in", NULL); ui_card(x, y, w, 3 * SET_ROW); static const char* const after[4] = {"Never", "1 min", "5 min", "15 min"}; int now = 0; for (int i = 0; i < 4; i++) if (LOCK_AFTER[i] == conf.lock_after) now = i;
    set_row(x, y, w, SET_ROW, "Sign in automatically", "Starts without asking for the password", 44); ui_switch(UI_ID(AUTOLOGIN, 0), right - 38, y + 14, conf.autologin, 0); hit_autologin = place(right - 38, y + 14, 38, 22); y += SET_ROW;
    set_line(x, y, w); set_row(x, y, w, SET_ROW, "Lock the screen", "After this time without the mouse or keyboard", 290); hit_lock_after = place(right - 280, y + 10, 280, 30); ui_segments(UI_ID(LOCK, 0), hit_lock_after.x, hit_lock_after.y, 280, 30, after, 4, now); y += SET_ROW;
    set_line(x, y, w); set_row(x, y, w, SET_ROW, "Lock before sleep", NULL, 44); ui_switch(UI_ID(SLEEP, 0), right - 38, y + 14, conf.lock_on_sleep, 0); hit_sleep = place(right - 38, y + 14, 38, 22); return y + SET_ROW;
}
static void overlay(int x, int y, int w, int h) {
    memset(hit_fields, 0, sizeof(hit_fields)); memset(&hit_ok, 0, sizeof(hit_ok));
    if (form != FORM_NONE) {
        static const char* const password_labels[3] = {"Current password", "New password", "New password again"}; static const char* const add_labels[4] = {"Full name", "Account name", "Password", "Your own password"};
        int fields = form_fields(), left, width = w - 24 < 420 ? w - 24 : 420; const struct aurora_user* u = &users[selected]; char title[120], text[260]; bool wrong = false; text[0] = 0;
        if (form == FORM_PASSWORD) { snprintf(title, sizeof(title), "New password for %.64s", shown_name(u)); if (u->password == AURORA_PW_NONE) snprintf(text, sizeof(text), "This account has no password yet: leave the first field empty."); }
        else if (form == FORM_ADD) snprintf(title, sizeof(title), "New account");
        else if (form == FORM_ADMIN) { snprintf(title, sizeof(title), u->admin ? "Make %.64s a standard account?" : "Make %.64s an administrator?", shown_name(u)); snprintf(text, sizeof(text), u->admin ? "They can no longer install programs or change the system." : "Administrators can install programs, change the system and see every file."); }
        else { snprintf(title, sizeof(title), "Delete the account %.64s?", shown_name(u)); snprintf(text, sizeof(text), "The files in %.100s stay on the disk.", u->home); }
        int lines = text[0] ? 1 + ui_txt_w(text, 13, 0) / (width - 48) : 0, height = 56 + (lines ? lines * 19 + 4 : 0) + fields * 58 + (form == FORM_ADD ? 44 : 0) + 66, fy = set_sheet(x, y, w, h, width, height, title, text[0] ? text : NULL, &left), fw = width - 48;
        for (int i = 0; i < fields; i++) {
            const char* label = form == FORM_PASSWORD ? password_labels[i] : form == FORM_ADD ? add_labels[i] : "Your password"; bool secret = form != FORM_ADD || i >= 2; if (form == FORM_PASSWORD && i == 2 && inputs[2].text[0] && strncmp(inputs[1].text, inputs[2].text, strlen(inputs[2].text))) wrong = true;
            ui_txt(left, fy + 6, label, 12, 0, UI_SUB); if (form == FORM_PASSWORD && i == 2 && wrong) ui_txt_r(left + fw, fy + 6, "Not the same", 12, 0, UI_ORANGE); if (form == FORM_ADD && i == 1 && name_problem(inputs[1].text)) ui_txt_r(left + fw, fy + 6, name_problem(inputs[1].text), 12, 0, UI_ORANGE); ui_entry(UI_ID(FIELD, i), left, fy + 17, fw, 32, &inputs[i], i == field, form == FORM_ADD && i == 1 ? "small letters, no spaces" : NULL, 0, secret ? UI_SECRET : 0); hit_fields[i] = place(left, fy + 17, fw, 32); fy += 58;
        }
        if (form == FORM_ADD) { ui_txt(left, fy + 16, "Administrator", 14, 0, UI_TEXT); ui_switch(UI_ID(FORM_IS_ADMIN, 0), left + fw - 38, fy + 5, add_admin, 0); fy += 44; }
        const char* yes = form == FORM_PASSWORD ? "Change" : form == FORM_ADD ? "Create" : form == FORM_DELETE ? "Delete" : "Continue"; bool busy = agent_pid > 0;
        hit_ok = place(left + fw - 110, fy + 8, 110, 34); ui_button(UI_ID(FORM_OK, 0), hit_ok.x, hit_ok.y, 110, 34, busy ? "Waiting..." : yes, 0, UI_PRIMARY | (form == FORM_DELETE ? UI_DANGER : 0) | (busy ? UI_OFF : 0)); ui_button(UI_ID(FORM_CANCEL, 0), left + fw - 220, fy + 8, 100, 34, "Cancel", 0, 0);
    }
    static char reported[600]; char controls[600];   /* window-local centres of the controls (tests drive the page by them) */
#define C(r) (r).x + (r).w / 2, (r).y + (r).h / 2
    snprintf(controls, sizeof(controls), "[64] SETTINGS USERS CONTROLS password=%d,%d add=%d,%d autologin=%d,%d lock_after=%d,%d,%d sleep=%d,%d field0=%d,%d field1=%d,%d field2=%d,%d field3=%d,%d ok=%d,%d\n",
             C(hit_password), C(hit_add), C(hit_autologin), hit_lock_after.x, hit_lock_after.y + 15, hit_lock_after.w, C(hit_sleep), C(hit_fields[0]), C(hit_fields[1]), C(hit_fields[2]), C(hit_fields[3]), C(hit_ok));
#undef C
    if (strcmp(controls, reported)) { strcpy(reported, controls); fputs(controls, stdout); fflush(stdout); }
}
static void open_form(int which) { form = which; clear_inputs(); add_admin = false; if (which == FORM_PASSWORD && users[selected].password == AURORA_PW_NONE) field = 1; settings_redraw(); }
static void close_form(void) { form = FORM_NONE; clear_inputs(); settings_redraw(); }
static void click(int id, int x, int y) {
    (void)y; int i = UI_INDEX(id);
    switch (UI_KIND(id)) {
    case USER: if (i < count) selected = i; break;
    case FIELD: field = i; ui_edit_click(&inputs[i], id, x); break;
    case FORM_IS_ADMIN: add_admin = !add_admin; break;
    case FORM_CANCEL: close_form(); break;
    case FORM_OK: submit(); break;
    case PASSWORD: if (count) open_form(FORM_PASSWORD); break;
    case ADD: open_form(FORM_ADD); break;
    case ADMIN: if (count) open_form(FORM_ADMIN); break;
    case DELETE: if (count) open_form(FORM_DELETE); break;
    case AUTOLOGIN: conf.autologin = !conf.autologin; save_conf(); break;
    case SLEEP: conf.lock_on_sleep = !conf.lock_on_sleep; save_conf(); break;
    case LOCK: if (i < 4) { conf.lock_after = LOCK_AFTER[i]; save_conf(); } break;
    }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (form == FORM_NONE) return false;
    int fields = form_fields(); bool enter_key = sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter;
    if (sym == XKB_KEY_Escape) close_form();
    else if (enter_key) { if (field + 1 < fields) field++; else submit(); }
    else if (fields && (sym == XKB_KEY_Tab || sym == XKB_KEY_Down)) field = (field + 1) % fields; else if (fields && (sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Up)) field = (field + fields - 1) % fields;
    else if (fields) ui_edit_key(&inputs[field], sym, mods, utf8);
    return true;
}
const struct settings_page settings_users = {"users", "Users", G_USERS, 0x7ED69B, "account password administrator login sign in lock screen", enter, leave, draw, overlay, click, NULL, key, tick};
