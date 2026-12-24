/* Settings > Users: the accounts (/etc/passwd: uid 1000 and up), their password and administrator state, adding and
 * deleting accounts, changing passwords, and the login options (automatic login, lock after idle time, lock before
 * sleep: AURORA_LOGIN_CONF, re-read by the desktop through "reload-login"). Account changes are made by the helper
 * /usr/libexec/nexus-auth (set-user-ID root on ext4 roots; on a FAT root /etc cannot be written and the page says so),
 * and the authentication dialog runs it (aurora_authdialog.h, --account): this page hands over the operation and, on a
 * pipe, the new password; the dialog says in its own words what will happen and asks for the user's password, which
 * this page never sees. */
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
static bool writable, helper;
static pid_t dialog = -1; static const char* dialog_what; static char dialog_done[120];   /* the running dialog, the operation's name in the log and what the page says afterwards */
enum { FORM_NONE, FORM_PASSWORD, FORM_ADD, FORM_ADMIN, FORM_DELETE };
static int form, field;              /* the open form and its focused field */
static int form_fields(void) { return form == FORM_PASSWORD ? 2 : form == FORM_ADD ? 3 : 0; }
static struct ui_edit inputs[3];     /* password: new, again | add: full name, account, password */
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
    printf("[64] SETTINGS USERS count=%d writable=%d helper=%d autologin=%d lock_after=%d agent=%d\n", count, writable, helper, conf.autologin, conf.lock_after, writable && aurora_authz_available()); fflush(stdout);
    settings_redraw();
}
static void save_conf(void) {
    if (!aurora_login_conf_save(&conf)) { settings_message("The sign-in options could not be saved."); return; }
    char reply[128]; settings_request("reload-login\n", reply, sizeof(reply));
    printf("[64] SETTINGS LOGIN autologin=%d lock_after=%d lock_on_sleep=%d\n", conf.autologin, conf.lock_after, conf.lock_on_sleep); fflush(stdout);

}
/* Starts the dialog, in its own process, for one of the account helper's operations; fresh: the new password, or NULL.
 * what: its name in the log; dialog_done has the sentence for a good end. */
static void begin(const char* what, const char* const* operation, const char* fresh) {
    int p[2] = {-1, -1}; pid_t pid = -1; char line[80]; int n = snprintf(line, sizeof(line), "%s\n", fresh ? fresh : "");
    if (!fresh || (!pipe2(p, O_CLOEXEC) && write(p[1], line, (size_t)n) == n)) pid = fork();   /* (it is in the pipe before anybody can close the other end) */
    explicit_bzero(line, sizeof(line));
    if (!pid) {
        const char* argv[20] = {"aurora-app", "authenticate", AURORA_ACTION_ACCOUNTS, "--app", "System Settings"}; int k = 5;
        if (fresh) { if (p[0] == 3 ? fcntl(3, F_SETFD, 0) : dup2(p[0], 3) != 3) _exit(2); argv[k++] = "--newpass"; argv[k++] = "3"; }
        argv[k++] = "--account"; while (*operation && k < 19) argv[k++] = *operation++;
        execv("/proc/self/exe", (char* const*)argv); execv("/bin/aurora-app", (char* const*)argv); _exit(2);
    }
    if (p[0] >= 0) { close(p[0]); close(p[1]); }
    if (pid < 0) { settings_message("The password dialog did not start."); return; }
    dialog = pid; dialog_what = what; printf("[64] SETTINGS USERS AUTH started action=%s\n", AURORA_ACTION_ACCOUNTS); fflush(stdout);
}
static bool tick(void) {   /* how the dialog ended: aurora_authdialog.h */
    if (dialog <= 0) return false;
    int status; pid_t got = waitpid(dialog, &status, WNOHANG); if (!got || (got < 0 && errno == EINTR)) return false;
    int code = got == dialog && WIFEXITED(status) ? WEXITSTATUS(status) : 2; dialog = -1;
    printf("[64] SETTINGS USERS AUTH result=%d\n", code);
    if (code && code < AURORA_AUTH_HELPER_FAILED) { fflush(stdout); settings_message(code == 1 ? "Nothing was changed." : code == 3 ? "Only administrators can change accounts." : code == 4 ? "Too many wrong passwords. Try again in a minute." : "The password dialog did not start."); return true; }
    if (code) code -= AURORA_AUTH_HELPER_FAILED;
    printf("[64] SETTINGS USERS %s code=%d\n", dialog_what, code); fflush(stdout);
    if (!code) { settings_message(dialog_done); form = FORM_NONE; clear_inputs(); } else settings_message(code == AURORA_AUTH_INVALID ? "This name is in use or not allowed." : code == AURORA_AUTH_NO_PASSWORD ? "An administrator needs a password. Set one for this account first." : aurora_auth_message(code));
    load(); return true;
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
    struct aurora_user* u = count ? &users[selected] : NULL; if (dialog > 0) return;
    for (int i = 0; i < 3; i++) if (strlen(inputs[i].text) > 63) { settings_message("At most 63 characters in a field."); return; }
    if (form == FORM_ADD) {
        const char* name = inputs[1].text; const char* operation[] = {"useradd", name, inputs[0].text[0] ? inputs[0].text : name, add_admin ? "1" : "0", NULL};
        if (!name[0] || name_problem(name)) { field = 1; settings_message(name[0] ? "Choose another account name." : "An account name is needed."); return; }
        if (!inputs[2].text[0]) { field = 2; settings_message("A password is needed."); return; }
        snprintf(dialog_done, sizeof(dialog_done), "The account %.31s was created.", name); begin("Add user", operation, inputs[2].text);
    } else if (form == FORM_PASSWORD && u) {
        const char* operation[] = {"passwd", u->name, NULL};
        if (!inputs[0].text[0]) { settings_message("Type a new password."); return; }
        if (strcmp(inputs[0].text, inputs[1].text)) { settings_message("The new passwords do not match."); return; }
        snprintf(dialog_done, sizeof(dialog_done), "The password of %s was changed.", u->name); begin("Change password", operation, inputs[0].text);
    } else if (form == FORM_ADMIN && u) {
        const char* operation[] = {"admin", u->name, u->admin ? "0" : "1", NULL};
        snprintf(dialog_done, sizeof(dialog_done), "%s is now %s.", u->name, u->admin ? "a standard account" : "an administrator"); begin("Administrator", operation, NULL);
    } else if (form == FORM_DELETE && u) {
        const char* operation[] = {"userdel", u->name, NULL};
        snprintf(dialog_done, sizeof(dialog_done), "The account %s was deleted.", u->name); begin("Delete user", operation, NULL);
    }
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
        static const char* const password_labels[2] = {"New password", "New password again"}; static const char* const add_labels[3] = {"Full name", "Account name", "Password"};
        int fields = form_fields(), left, width = w - 24 < 420 ? w - 24 : 420; const struct aurora_user* u = &users[selected]; char title[120], text[260]; bool wrong = false; text[0] = 0;
        if (form == FORM_PASSWORD) snprintf(title, sizeof(title), "New password for %.64s", shown_name(u));
        else if (form == FORM_ADD) snprintf(title, sizeof(title), "New account");
        else if (form == FORM_ADMIN) { snprintf(title, sizeof(title), u->admin ? "Make %.64s a standard account?" : "Make %.64s an administrator?", shown_name(u)); snprintf(text, sizeof(text), u->admin ? "They can no longer install programs or change the system." : "Administrators can install programs, change the system and see every file."); }
        else { snprintf(title, sizeof(title), "Delete the account %.64s?", shown_name(u)); snprintf(text, sizeof(text), "The files in %.100s stay on the disk.", u->home); }
        int lines = text[0] ? 1 + ui_txt_w(text, 13, 0) / (width - 48) : 0, height = 56 + (lines ? lines * 19 + 4 : 0) + fields * 58 + (form == FORM_ADD ? 44 : 0) + 66, fy = set_sheet(x, y, w, h, width, height, title, text[0] ? text : NULL, &left), fw = width - 48;
        for (int i = 0; i < fields; i++) {
            const char* label = form == FORM_PASSWORD ? password_labels[i] : add_labels[i]; bool secret = form != FORM_ADD || i >= 2; if (form == FORM_PASSWORD && i == 1 && inputs[1].text[0] && strncmp(inputs[0].text, inputs[1].text, strlen(inputs[1].text))) wrong = true;
            ui_txt(left, fy + 6, label, 12, 0, UI_SUB); if (wrong) ui_txt_r(left + fw, fy + 6, "Not the same", 12, 0, UI_ORANGE); if (form == FORM_ADD && i == 1 && name_problem(inputs[1].text)) ui_txt_r(left + fw, fy + 6, name_problem(inputs[1].text), 12, 0, UI_ORANGE); ui_entry(UI_ID(FIELD, i), left, fy + 17, fw, 32, &inputs[i], i == field, form == FORM_ADD && i == 1 ? "small letters, no spaces" : NULL, 0, secret ? UI_SECRET : 0); hit_fields[i] = place(left, fy + 17, fw, 32); fy += 58;
        }
        if (form == FORM_ADD) { ui_txt(left, fy + 16, "Administrator", 14, 0, UI_TEXT); ui_switch(UI_ID(FORM_IS_ADMIN, 0), left + fw - 38, fy + 5, add_admin, 0); fy += 44; }
        const char* yes = form == FORM_PASSWORD ? "Change" : form == FORM_ADD ? "Create" : form == FORM_DELETE ? "Delete" : "Continue"; bool busy = dialog > 0;
        hit_ok = place(left + fw - 110, fy + 8, 110, 34); ui_button(UI_ID(FORM_OK, 0), hit_ok.x, hit_ok.y, 110, 34, busy ? "Waiting..." : yes, 0, UI_PRIMARY | (form == FORM_DELETE ? UI_DANGER : 0) | (busy ? UI_OFF : 0)); ui_button(UI_ID(FORM_CANCEL, 0), left + fw - 220, fy + 8, 100, 34, "Cancel", 0, 0);
    }
    static char reported[600]; char controls[600];   /* window-local centres of the controls (tests drive the page by them) */
#define C(r) (r).x + (r).w / 2, (r).y + (r).h / 2
    snprintf(controls, sizeof(controls), "[64] SETTINGS USERS CONTROLS password=%d,%d add=%d,%d autologin=%d,%d lock_after=%d,%d,%d sleep=%d,%d field0=%d,%d field1=%d,%d field2=%d,%d field3=%d,%d ok=%d,%d\n",
             C(hit_password), C(hit_add), C(hit_autologin), hit_lock_after.x, hit_lock_after.y + 15, hit_lock_after.w, C(hit_sleep), C(hit_fields[0]), C(hit_fields[1]), C(hit_fields[2]), C(hit_fields[3]), C(hit_ok));
#undef C
    if (strcmp(controls, reported)) { strcpy(reported, controls); fputs(controls, stdout); fflush(stdout); }
}
static void open_form(int which) { form = which; clear_inputs(); add_admin = false; settings_redraw(); }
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
