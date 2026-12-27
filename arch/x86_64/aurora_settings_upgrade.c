/* Settings > System Upgrade: upgrade this FAT32 disk to the full NexusOS system (an ext4 root with the Debian base:
 * apt and the Software app, system services, printing, core updates) keeping every file - documents, browser
 * profiles, Wine programs, settings - and afterwards keep the result or go back to the old disk.
 *
 * The work is done while NexusOS is shut down, on the PC that runs it: the page writes a request on this disk and the
 * launcher (arch/x86_64/build.py desktop -> arch/x86_64/migrate_disk.py) carries it out before the next start, with
 * its progress in the launcher's window. Files (below ~/.local/state/nexus/upgrade of the desktop account /home/nexus:
 * on a FAT32 root the desktop user can write only there and in /tmp, kernel.c private_path):
 *   FAT disk   request.json   {"version": 1, "user": ..., "password_hash": ..., "hostname": ..., "timezone": ...,
 *                             "locale": ...}: the account's password on the full system (sudo, Software and printing
 *                             need one; hashed here, never stored in clear), written atomically
 *              failed.json    the launcher's reason when an attempt failed (the old disk is unchanged)
 *   new disk   result.json    the launcher's report: files compared, differences, names whose case was not known
 *              rollback-request / finish-request   go back to the old disk / delete it, at the next start
 * Serial lines for tests: "[64] UPGRADE STATE ...", "[64] UPGRADE CONTROLS ...", "[64] UPGRADE REQUEST ...". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_auth.h"
#include "aurora_filekit.h"
#include "aurora_settings.h"
#include "aurora_ui.h"
#include "aurora_update.h"

#define DIR_PATH "/home/nexus/.local/state/nexus/upgrade"   /* = migrate_disk.py UPDIR */
#define REQUEST_PATH DIR_PATH "/request.json"
#define FAILED_PATH DIR_PATH "/failed.json"
#define RESULT_PATH DIR_PATH "/result.json"
#define ROLLBACK_PATH DIR_PATH "/rollback-request"
#define FINISH_PATH DIR_PATH "/finish-request"
enum { ROOT_OTHER, ROOT_FAT, ROOT_EXT4 };
static int root_kind;
static bool requested, rollback_requested, finish_requested, firstboot_running, firstboot_failed;
static char failure[420], result_text[3][200], hostname[64], timezone_name[64], locale_name[48], user_name[33], old_disk[80];
static unsigned long long used_bytes, total_bytes; static unsigned packages;
static struct ui_edit inputs[2]; static int field = -1;   /* password, confirm */
enum { FIELD = 1, GO, CANCEL, SHUTDOWN, KEEP, BACK };
struct rect { int x, y, w, h; };
static struct rect hit_fields[2], hit_go, hit_cancel, hit_shutdown, hit_keep, hit_back;

static bool exists(const char* path) { struct stat st; return !stat(path, &st); }
static size_t read_text(const char* path, char* out, size_t size) {
    out[0] = 0; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    ssize_t n = read(fd, out, size - 1); close(fd); if (n < 0) n = 0; out[n] = 0; return (size_t)n;
}
/* the first line of a file, only characters of `allowed` (else empty) */
static void read_word(const char* path, char* out, size_t size, const char* allowed) {
    char text[256]; read_text(path, text, sizeof(text)); text[strcspn(text, "\r\n")] = 0;
    size_t n = strlen(text); if (!n || n >= size || strspn(text, allowed) != n || strstr(text, "..")) { out[0] = 0; return; }
    memcpy(out, text, n + 1);
}
/* "key": number or "key": "string" of a small flat JSON object (the launcher's own files) */
static long long json_number(const char* json, const char* key) {
    char pattern[64]; snprintf(pattern, sizeof(pattern), "\"%s\":", key); const char* p = strstr(json, pattern);
    return p ? strtoll(p + strlen(pattern), NULL, 10) : -1;
}
static void json_string(const char* json, const char* key, char* out, size_t size) {
    char pattern[64]; snprintf(pattern, sizeof(pattern), "\"%s\": \"", key); const char* p = strstr(json, pattern); out[0] = 0;
    if (!p) return; p += strlen(pattern); size_t n = 0;
    while (*p && *p != '"' && n + 1 < size) { char c = *p++; if (c == '\\' && *p) c = *p++; out[n++] = (unsigned char)c < 32 ? ' ' : c; }
    out[n] = 0;
}
static void load(void) {
    struct statfs fs; root_kind = ROOT_OTHER; used_bytes = total_bytes = 0;
    if (!statfs("/", &fs)) {
        root_kind = fs.f_type == 0x4d44 ? ROOT_FAT : fs.f_type == 0xEF53 ? ROOT_EXT4 : ROOT_OTHER;
        total_bytes = (unsigned long long)fs.f_blocks * (unsigned long long)fs.f_bsize; used_bytes = total_bytes - (unsigned long long)fs.f_bfree * (unsigned long long)fs.f_bsize;
    }
    requested = exists(REQUEST_PATH); rollback_requested = exists(ROLLBACK_PATH); finish_requested = exists(FINISH_PATH);
    read_word("/etc/hostname", hostname, sizeof(hostname), "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-");
    if (!hostname[0]) snprintf(hostname, sizeof(hostname), "nexus");
    read_word("/etc/timezone", timezone_name, sizeof(timezone_name), "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+-/");
    const char* lang = getenv("LANG"); locale_name[0] = 0;
    if (lang && strlen(lang) < sizeof(locale_name) && strspn(lang, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.@-") == strlen(lang)) snprintf(locale_name, sizeof(locale_name), "%s", lang);
    struct aurora_user me; if (aurora_user_by_uid(getuid(), &me)) snprintf(user_name, sizeof(user_name), "%s", me.name); else snprintf(user_name, sizeof(user_name), "nexus");
    char json[4096]; failure[0] = 0;
    if (read_text(FAILED_PATH, json, sizeof(json))) json_string(json, "reason", failure, sizeof(failure));
    for (int i = 0; i < 3; i++) result_text[i][0] = 0;
    old_disk[0] = 0; firstboot_running = firstboot_failed = false; packages = 0;
    if (read_text(RESULT_PATH, json, sizeof(json))) {
        char when[40]; json_string(json, "upgraded", when, sizeof(when)); if (strlen(when) > 16 && when[10] == 'T') { when[10] = ' '; when[16] = 0; } json_string(json, "old_disk", old_disk, sizeof(old_disk));
        snprintf(result_text[0], sizeof(result_text[0]), "Upgraded on %s: %lld files (%.2f GB) were copied and compared, with %lld differences.",
                 when, json_number(json, "files"), (double)json_number(json, "bytes") / 1e9, json_number(json, "differences"));
        snprintf(result_text[1], sizeof(result_text[1]), "%lld file names from the old disk had no known capitalisation and are kept in lower case.",
                 json_number(json, "names_kept_lower_case"));
        snprintf(result_text[2], sizeof(result_text[2]), "The old disk is kept as %s on the PC until you choose.", old_disk[0] ? old_disk : "desktop64-fat.img");
    }
    if (root_kind == ROOT_EXT4) {   /* the first start installs the Debian base: is it still running, how far */
        static char status[1 << 20]; size_t n = read_text("/var/lib/dpkg/status", status, sizeof(status));
        for (const char* p = status; n && (p = strstr(p, "Status: install ok installed")); p++) packages++;
        int out[2];
        if (!pipe2(out, O_CLOEXEC)) {
            pid_t pid = fork();
            if (!pid) { dup2(out[1], 1); int null = open("/dev/null", O_WRONLY); if (null >= 0) dup2(null, 2); execl("/usr/bin/nexusctl", "nexusctl", "is-active", "nexus-firstboot", (char*)NULL); _exit(127); }
            close(out[1]); char text[64] = ""; ssize_t r = pid > 0 ? read(out[0], text, sizeof(text) - 1) : -1; close(out[0]);
            if (pid > 0) waitpid(pid, NULL, 0);
            if (r > 0) { text[r] = 0; firstboot_running = !strncmp(text, "activating", 10); firstboot_failed = !strncmp(text, "failed", 6); }
        }
    }
    const char* state = root_kind == ROOT_FAT ? (requested ? "scheduled" : failure[0] ? "failed" : "fat") :
                        root_kind == ROOT_EXT4 ? (result_text[0][0] ? (rollback_requested ? "rollback-scheduled" : finish_requested ? "finish-scheduled" : "upgraded") : "full") : "other";
    printf("[64] UPGRADE STATE %s used=%llu firstboot=%d packages=%u%s%s\n", state, used_bytes, firstboot_running ? 1 : firstboot_failed ? 2 : 0, packages, failure[0] ? " reason=" : "", failure); fflush(stdout);
    settings_redraw();
}
static bool write_file(const char* path, const char* text) {
    char dir[] = DIR_PATH; for (char* p = dir + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(dir, 0755); *p = '/'; }
    mkdir(dir, 0755);
    char part[128]; snprintf(part, sizeof(part), "%s.part", path);
    int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); if (fd < 0) return false;
    size_t n = strlen(text); bool ok = write(fd, text, n) == (ssize_t)n && !fsync(fd);
    if (close(fd)) ok = false;
    if (!ok || rename(part, path)) { unlink(part); return false; }
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);   /* the rename itself, committed before "Shut Down Now" */
    if (dfd >= 0) { fsync(dfd); close(dfd); }
    return true;
}
static void schedule(void) {
    if (strlen(inputs[0].text) < 6) {
        field = 0; ui_edit_all(&inputs[field]);
        settings_message("The password needs at least 6 characters."); return;
    }
    if (strcmp(inputs[0].text, inputs[1].text)) {
        field = 1; ui_edit_all(&inputs[field]);
        puts("[64] UPGRADE VALIDATION mismatch"); fflush(stdout);
        settings_message("Passwords do not match. Re-enter the second password."); return;
    }
    char hash[256];
    if (!aurora_make_hash(inputs[0].text, hash, sizeof(hash))) { settings_message("Could not make the password hash (no random source)."); return; }
    explicit_bzero(inputs, sizeof(inputs)); field = -1;
    char json[1024]; time_t now = time(NULL); struct tm tm; gmtime_r(&now, &tm); char when[32]; strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm);
    snprintf(json, sizeof(json), "{\"version\": 1, \"requested\": \"%s\", \"user\": \"%s\", \"password_hash\": \"%s\", \"hostname\": \"%s\"%s%s%s%s%s%s}\n",
             when, user_name, hash, hostname, timezone_name[0] ? ", \"timezone\": \"" : "", timezone_name, timezone_name[0] ? "\"" : "",
             locale_name[0] ? ", \"locale\": \"" : "", locale_name, locale_name[0] ? "\"" : "");
    if (!write_file(REQUEST_PATH, json)) { char text[160]; snprintf(text, sizeof(text), "Could not write the request: %s", strerror(errno)); settings_message(text); return; }
    unlink(FAILED_PATH);
    printf("[64] UPGRADE REQUEST written user=%s host=%s\n", user_name, hostname); fflush(stdout);
    settings_message("The upgrade is scheduled: it starts the next time NexusOS starts.");
    load();
}
static void cancel(void) {
    const char* path = root_kind == ROOT_FAT ? REQUEST_PATH : rollback_requested ? ROLLBACK_PATH : FINISH_PATH;
    if (unlink(path) && errno != ENOENT) { settings_message("Could not cancel it."); return; }
    printf("[64] UPGRADE CANCELLED %s\n", path); fflush(stdout); settings_message("Cancelled."); load();
}
static void ask(const char* path, const char* what) {
    if (!write_file(path, "requested\n")) { char text[160]; snprintf(text, sizeof(text), "Could not ask for it: %s", strerror(errno)); settings_message(text); return; }
    printf("[64] UPGRADE %s requested\n", what); fflush(stdout); load();
}
static void shutdown_now(void) {
    printf("[64] UPGRADE SHUTDOWN requested\n"); fflush(stdout);
    if (kill(1, SIGTERM)) settings_message("Could not shut down: use the menu (Shut Down).");
    else settings_message("Shutting down...");
}
static void enter(void) { explicit_bzero(inputs, sizeof(inputs)); field = -1; load(); }
static void leave(void) { explicit_bzero(inputs, sizeof(inputs)); field = -1; }
/* the state of the disk: a coloured icon, a title, a sentence; returns the bottom */
static int hero(int x, int y, int w, int glyph, uint32_t color, const char* title, const char* text) {
    int lines = 1 + ui_txt_w(text, 13, 0) / (w - 104), h = 60 + lines * 19; if (h < 88) h = 88; ui_card(x, y, w, h); set_badge(x + 20, y + 20, 48, glyph, color); ui_txt_fit(x + 86, y + 32, w - 104, title, 16, 1, UI_TEXT); ui_para(x + 86, y + 46, w - 104, text, 13, 19, UI_SUB, 5); return y + h;
}
static void fact(int x, int y, int w, const char* label, const char* value) { ui_txt(x + 16, y + 21, label, 14, 0, UI_TEXT); ui_txt_fit(x + w - 16 - (ui_txt_w(value, 14, 0) < w * 6 / 10 ? ui_txt_w(value, 14, 0) : w * 6 / 10), y + 21, w * 6 / 10, value, 14, 0, UI_SUB); }
static int buttons(int x, int y, const char* first, struct rect* a, int a_id, int glyph, const char* second, struct rect* b, int b_id) {
    int bw = 0; if (first) { bw = ui_button_w(first, glyph); ui_button(UI_ID(a_id, 0), x, y, bw, 34, first, glyph, UI_PRIMARY); *a = (struct rect){x, y, bw, 34}; bw += 10; }
    if (second) { int sw = ui_button_w(second, 0); ui_button(UI_ID(b_id, 0), x + bw, y, sw, 34, second, 0, 0); *b = (struct rect){x + bw, y, sw, 34}; }
    return y + 34;
}
static int draw(int x, int y, int w) {
    memset(hit_fields, 0, sizeof(hit_fields)); hit_go = hit_cancel = hit_shutdown = hit_keep = hit_back = (struct rect){0, 0, 0, 0}; char text[360], used[32], total[32], need[32];
    file_size_text(used, sizeof(used), (int64_t)used_bytes); file_size_text(total, sizeof(total), (int64_t)total_bytes); file_size_text(need, sizeof(need), (int64_t)used_bytes + 1600000000);
    if (root_kind == ROOT_FAT) {
        if (requested) {
            y = hero(x, y, w, G_CLOCK, 0x5E5CE6, "The upgrade is ready to start", "Shut down now. The upgrade runs when NexusOS is started again: a window on the PC shows its progress, then the upgraded system starts.");
            y = buttons(x, y + 18, "Shut down now", &hit_shutdown, SHUTDOWN, G_POWER, "Do not upgrade", &hit_cancel, CANCEL);
        } else {
            y = hero(x, y, w, G_ARROW_UP, 0x0A84FF, "Upgrade to the full system", "This disk has the basic system (FAT32). The full one adds the Software app and apt, printing, system services, signed updates and permissions for every file.");
            if (failure[0]) { snprintf(text, sizeof(text), "The last attempt did not finish, and nothing was changed: %.250s", failure); y = set_note(x, y + 14, w, G_WARN, UI_ORANGE, text); }
            y = set_head(x, y + SET_GAP, w, "What happens", NULL); static const struct { int glyph; const char* text; } steps[3] = {
                {G_CHECK, "Everything is kept: documents, browser profiles, Windows programs and settings."}, {G_SHIELD, "Every file is compared with the original before the new disk is used."}, {G_RESTORE, "The old disk stays on the PC until you keep the upgrade or go back to it."}};
            ui_card(x, y, w, 3 * 36 + 12); for (int i = 0; i < 3; i++) { ui_glyph(steps[i].glyph, x + 18, y + 16 + i * 36, 16, UI_GREEN); ui_txt_fit(x + 46, y + 24 + i * 36, w - 60, steps[i].text, 13, 0, UI_TEXT); } y += 3 * 36 + 12;
            snprintf(text, sizeof(text), "%s are in use here. The PC needs about %s free beside the disk file.", used, need); y = set_note(x, y + 12, w, G_DISK, UI_FAINT, text);
            snprintf(text, sizeof(text), "Password for %s", user_name); y = set_head(x, y + SET_GAP, w, text, "The full system asks for it when a program is installed. It needs at least 6 characters."); int fw = (w - 12) / 2;
            for (int i = 0; i < 2; i++) { hit_fields[i] = (struct rect){x + i * (fw + 12), y, fw, 34}; ui_entry(UI_ID(FIELD, i), hit_fields[i].x, y, fw, 34, &inputs[i], i == field, i ? "The same again" : "Password", G_LOCK, UI_SECRET); }
            y += 50; const char* label = "Upgrade at the next start"; int bw = ui_button_w(label, 0); ui_button(UI_ID(GO, 0), x, y, bw, 34, label, 0, UI_PRIMARY); hit_go = (struct rect){x, y, bw, 34};
            snprintf(text, sizeof(text), "Computer: %s, time zone: %s", hostname, timezone_name[0] ? timezone_name : "UTC"); ui_txt_fit(x + bw + 16, y + 17, w - bw - 16, text, 12, 0, UI_FAINT); y += 34;
        }
    } else if (root_kind == ROOT_EXT4 && result_text[0][0]) {
        if (firstboot_running) { snprintf(text, sizeof(text), "The system packages are being installed: %u so far. Programs can be used meanwhile, please keep NexusOS running.", packages); y = hero(x, y, w, G_DOWNLOAD, 0xFF9F0A, "Almost done", text); }
        else if (firstboot_failed) y = hero(x, y, w, G_WARN, 0xFF453A, "The first start did not finish", "The system packages could not be installed. Nothing of yours is lost: the old disk is unchanged and you can go back to it.");
        else y = hero(x, y, w, G_CHECK, 0x34C759, "This is the full system", "The upgrade worked. Look around, then keep it or go back.");
        y += 14; for (int i = 0; i < 3; i++) y = set_note(x, y, w, i == 0 ? G_SHIELD : i == 1 ? G_TYPE : G_DISK, UI_FAINT, result_text[i]) + 6;
        y += 12;
        if (rollback_requested || finish_requested) {
            y = set_note(x, y, w, G_CLOCK, UI_ORANGE, rollback_requested ? "At the next start the old disk is used again. What changed here is kept beside it." : "At the next start the old disk is deleted on the PC.");
            y = buttons(x, y + 14, "Shut down now", &hit_shutdown, SHUTDOWN, G_POWER, "Cancel", &hit_cancel, CANCEL);
        } else y = buttons(x, y, firstboot_failed ? NULL : "Keep the full system", &hit_keep, KEEP, G_CHECK, "Go back to the old disk", &hit_back, BACK);   /* a broken full system is never kept: only the way back is offered */
    } else {
        bool full = root_kind == ROOT_EXT4; y = hero(x, y, w, full ? G_CHECK : G_INFO, full ? 0x34C759 : 0x64697A, full ? "This is the full system" : "Nothing to upgrade", full ? "There is nothing to upgrade. Programs and updates come from Software." : "Upgrades are for desktop disks with the basic system (FAT32).");
        char release[72]; aurora_release(release, sizeof(release)); bool known = release[0] != 0;   /* what nexus-update compares with */
        y += SET_GAP; ui_card(x, y, w, (known + (full ? 3 : 1)) * 42); if (known) { fact(x, y, w, "NexusOS version", release); y += 42; set_line(x, y, w); } fact(x, y, w, "Computer", hostname); y += 42;
        if (full) { snprintf(text, sizeof(text), "%s of %s", used, total); set_line(x, y, w); fact(x, y, w, "In use on this disk", text); y += 42; snprintf(text, sizeof(text), "%u", packages); set_line(x, y, w); fact(x, y, w, "Installed packages", text); y += 42; }
    }
    static char reported[400]; char controls[400];   /* window-local control centres (tests drive the page by them) */
    #define C(r) (r).w ? (r).x + (r).w / 2 : 0, (r).w ? (r).y + (r).h / 2 : 0
    snprintf(controls, sizeof(controls), "[64] UPGRADE CONTROLS field0=%d,%d field1=%d,%d go=%d,%d cancel=%d,%d shutdown=%d,%d keep=%d,%d back=%d,%d\n",
             C(hit_fields[0]), C(hit_fields[1]), C(hit_go), C(hit_cancel), C(hit_shutdown), C(hit_keep), C(hit_back));
    #undef C
    if (strcmp(controls, reported)) { strcpy(reported, controls); fputs(controls, stdout); fflush(stdout); }
    return y;
}
static void click(int id, int x, int y) {
    (void)y; field = -1;
    switch (UI_KIND(id)) {
    case FIELD: field = UI_INDEX(id); ui_edit_click(&inputs[field], id, x); break;
    case GO: schedule(); break;
    case CANCEL: cancel(); break;
    case SHUTDOWN: shutdown_now(); break;
    case KEEP: ask(FINISH_PATH, "FINISH"); break;     /* both can be cancelled until the next start */
    case BACK: ask(ROLLBACK_PATH, "ROLLBACK"); break;
    }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (root_kind != ROOT_FAT || requested) return false;
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) { field = field == 0 ? 1 : 0; return true; }
    if (field < 0) return false;
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (field == 0) field = 1; else schedule(); return true; }
    return sym != XKB_KEY_Up && sym != XKB_KEY_Down && ui_edit_key(&inputs[field], sym, mods, utf8);
}
static bool tick(void) {   /* the first start's progress: refresh every 5 s until the Debian base is installed */
    static int count;
    if (root_kind != ROOT_EXT4 || !result_text[0][0] || (!firstboot_running && packages >= 100) || ++count < 100) return false;
    count = 0; load(); return true;
}
const struct settings_page settings_upgrade = {"upgrade", "System Upgrade", G_REFRESH, 0xFFC95C, "update full system fat32 ext4 disk debian", enter, leave, draw, NULL, click, NULL, key, tick};
