/* The command line of "aurora-app authenticate" (aurora_authdialog.h) and what it asks for, in words made from the
 * request itself. Shared by the dialog and by the secure attention key (aurora_sak.c), so that both read one command
 * line in one way and the banner says what the dialog does - and neither repeats what the starter calls it. */
#ifndef AURORA_AUTHTEXT_H
#define AURORA_AUTHTEXT_H
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aurora_authdialog.h"

#define AUTH_LINE_MAX 4096   /* the whole command line and its arguments: the secure attention key reads no more */
#define AUTH_ARGS_MAX 64
struct auth_request {
    char action[128], app[52];                          /* app: the name the starter gives itself, shortened, without quotation marks; "" none */
    const char* description;                            /* the starter's own words, NULL none */
    const char* const* account; int accounts;           /* --account: the operation and its arguments */
    const char* const* program; int programs;           /* -- PROGRAM ARG... */
    int pass_fd, new_fd;                                /* -1 none */
};
/* Somebody else's words in printable ASCII, every other byte as \xNN; what does not fit in most bytes ends with "...". No
 * other character is drawn: its picture would come from a font that the user's own files choose, at any size, and could
 * cover what the dialog itself says. */
static inline void auth_clean(char* out, size_t size, const char* text, size_t most) {
    size_t used = 0; const unsigned char* p = (const unsigned char*)text;
    for (; *p; p++) {
        bool plain = *p >= 32 && *p <= 126; size_t need = plain ? 1 : 4; if (used + need > most || used + need + 4 > size) break;
        if (plain) out[used++] = (char)*p; else used += (size_t)snprintf(out + used, 5, "\\x%02X", *p);
    }
    snprintf(out + used, size - used, "%s", *p ? "..." : "");
}
/* text will stand between quotation marks: it has none itself, so nobody ends the quote from inside */
static inline void auth_quotable(char* text) { for (; *text; text++) if (*text == '"') *text = '\''; }
static inline bool auth_account_name(const char* s) {   /* as nexus-auth takes it */
    if (!((*s >= 'a' && *s <= 'z') || *s == '_') || strlen(s) > 31) return false;
    for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-')) return false;
    return true;
}
/* One of the account helper's four operations: "create the administrator account bob"; false: none of them */
static inline bool auth_account_text(const char* const* a, int count, char* out, size_t size) {
    if (count < 2 || !auth_account_name(a[1])) return false;
    const char* last = a[count - 1]; bool yes = !strcmp(last, "1"), flag = yes || !strcmp(last, "0");
    if (count == 2 && !strcmp(a[0], "passwd")) snprintf(out, size, "change the password of %s", a[1]);
    else if (count == 2 && !strcmp(a[0], "userdel")) snprintf(out, size, "delete the account %s", a[1]);
    else if (count == 4 && flag && !strcmp(a[0], "useradd")) snprintf(out, size, "create the %saccount %s", yes ? "administrator " : "", a[1]);
    else if (count == 3 && flag && !strcmp(a[0], "admin")) snprintf(out, size, yes ? "make %s an administrator" : "make %s a standard account", a[1]);
    else return false;
    return true;
}
/* A program and its arguments as one line that can be read in one way only: what is not made of letters, digits and
 * _@%+=:,./- stands in double quotes, with a \ before " and \ and as \xNN every byte that is no printable ASCII and a
 * blank that follows a blank (so where a row ends at a blank, there was one). false: too long for out. */
static inline bool auth_command_text(const char* const* a, int count, char* out, size_t size) {
    size_t used = 0;
    for (int i = 0; i < count; i++) {
        bool plain = a[i][0] != 0;
        for (const char* p = a[i]; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("_@%+=:,./-", *p))) plain = false;
        if (used + 4 > size) return false;
        if (i) out[used++] = ' ';
        if (!plain) out[used++] = '"';
        for (const char* p = a[i]; *p; p++) {
            if (used + 6 > size) return false;   /* an escape, the closing quote and the end */
            if ((unsigned char)*p < 32 || (unsigned char)*p > 126 || (*p == ' ' && p > a[i] && p[-1] == ' ')) used += (size_t)snprintf(out + used, 5, "\\x%02X", (unsigned char)*p);
            else { if (*p == '"' || *p == '\\') out[used++] = '\\'; out[used++] = *p; }
        }
        if (!plain) out[used++] = '"';
    }
    if (used >= size) return false;
    out[used] = 0; return true;
}
static inline bool auth_fd(const char* text, int* fd) { char* end; long n = strtol(text, &end, 10); if (!*text || *end || n < 3 || n > 1024) return false; *fd = (int)n; return true; }
/* argv: aurora-app authenticate ACTION [--app NAME] [--description TEXT] [--passfd N] [--newpass N]
 * [--account OPERATION ARG... | -- PROGRAM ARG...]. NULL, or what is wrong with it. */
static inline const char* auth_parse(int argc, const char* const* argv, struct auth_request* r) {
    memset(r, 0, sizeof(*r)); r->pass_fd = r->new_fd = -1; size_t length = 0;
    for (int i = 0; i < argc; i++) length += strlen(argv[i]) + 1;
    if (argc > AUTH_ARGS_MAX || length >= AUTH_LINE_MAX) return "the command line is too long to be shown";
    if (argc < 3 || !argv[2][0] || argv[2][0] == '-' || strlen(argv[2]) >= sizeof(r->action)) return "an action is missing";
    for (const char* p = argv[2]; *p; p++) if (!(*p == '.' || *p == '-' || *p == '_' || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) return "bad action";
    snprintf(r->action, sizeof(r->action), "%s", argv[2]);
    for (int i = 3; i < argc; i++) {
        if (i + 1 >= argc) return "an option has no value";
        if (!strcmp(argv[i], "--")) { r->program = argv + i + 1; r->programs = argc - i - 1; break; }
        if (!strcmp(argv[i], "--account")) { r->account = argv + i + 1; r->accounts = argc - i - 1; break; }
        if (!strcmp(argv[i], "--app")) { auth_clean(r->app, sizeof(r->app), argv[++i], 40); auth_quotable(r->app); }
        else if (!strcmp(argv[i], "--description")) r->description = argv[++i];
        else if (!strcmp(argv[i], "--passfd")) { if (!auth_fd(argv[++i], &r->pass_fd)) return "bad --passfd"; }
        else if (!strcmp(argv[i], "--newpass")) { if (!auth_fd(argv[++i], &r->new_fd)) return "bad --newpass"; }
        else return "unknown option";
    }
    if (r->program && r->program[0][0] != '/') return "the program needs its full path";
    if ((r->program || r->account) && r->pass_fd >= 0) return "--passfd goes with neither a program nor an account operation";
    char text[128]; if (r->account && !auth_account_text(r->account, r->accounts, text, sizeof(text))) return "no such account operation";
    bool secret = r->account && (!strcmp(r->account[0], "passwd") || !strcmp(r->account[0], "useradd"));
    if (secret != (r->new_fd >= 0)) return secret ? "--newpass is missing" : "--newpass has no use here";
    /* what is checked follows from what will be done, whatever ACTION says */
    if (r->program) snprintf(r->action, sizeof(r->action), "%s", AURORA_ACTION_EXEC);
    if (r->account) snprintf(r->action, sizeof(r->action), "%s", AURORA_ACTION_ACCOUNTS);
    return NULL;
}
/* What the action means: "change the network settings" */
static inline void auth_action_text(const char* action, char* out, size_t size) {
    static const struct { const char* action; const char* what; } WHAT[] = {
        {AURORA_ACTION_ACCOUNTS, "change user accounts"}, {AURORA_ACTION_EXEC, "run a program as an administrator"},
        {"org.nexus.network.configure", "change the network settings"}, {"org.nexus.network.vpn", "connect or disconnect a VPN"},
        {"org.nexus.settings.datetime", "set the date and time"}, {"org.nexus.settings.hostname", "change the computer's name"},
        {"org.nexus.disks.manage", "manage disks (erase, check, encrypt)"},
        /* nexus-diskd (its own sentence names the operation and the drive) */
        {"org.freedesktop.udisks2.modify-device", "erase or change a removable drive"}, {"org.freedesktop.udisks2.modify-device-system", "erase or change an internal disk"},
        {"org.freedesktop.udisks2.filesystem-mount", "mount a removable drive"}, {"org.freedesktop.udisks2.filesystem-mount-system", "mount an internal disk"},
        {"org.freedesktop.udisks2.filesystem-unmount-others", "unmount a volume another user mounted"},
        {"org.freedesktop.udisks2.eject-media", "eject a drive"}, {"org.freedesktop.udisks2.eject-media-system", "eject an internal drive"},
        {"org.freedesktop.udisks2.power-off-drive", "power off a drive"}, {"org.freedesktop.udisks2.power-off-drive-system", "power off an internal drive"},
        {"org.freedesktop.udisks2.encrypted-unlock", "unlock an encrypted drive"}, {"org.freedesktop.udisks2.encrypted-unlock-system", "unlock an encrypted internal disk"},
        {"org.freedesktop.udisks2.encrypted-lock-others", "lock a volume another user unlocked"}, {"org.nexus.disks.health", "read a disk's health data"}};
    if (!strncmp(action, "org.freedesktop.login1.", 23)) { snprintf(out, size, "shut down, restart or suspend the computer"); return; }
    for (size_t i = 0; i < sizeof(WHAT) / sizeof(*WHAT); i++) if (!strcmp(WHAT[i].action, action)) { snprintf(out, size, "%s", WHAT[i].what); return; }
    snprintf(out, size, "perform %s", action);
}
#endif
