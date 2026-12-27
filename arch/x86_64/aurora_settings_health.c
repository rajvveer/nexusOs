/* System Health. Only inspect runtime entry points and kernel exports. Never
 * execute a program to identify it or interpret a report as a command. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <sys/utsname.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_settings.h"
#include "aurora_launch.h"
#include "aurora_recovery.h"
#include "aurora_ui.h"

enum { TAB = 1, REFRESH, SAFE, STARTUP, REPORTS, DISKS, UPDATES, FIRMWARE, PACKAGES, DISPLAY, NET, SOUND };
enum { RECOVERY, DRIVERS, APPS };
static int tab;
static bool scheduled, minimal;
static char archive[96], latest[244], version[130], audio[128];
struct device { char name[56], binding[96]; };
static struct device devices[24];
static int ndev;
static const struct runtime {
    const char *title, *binary, *alternative, *package;
} runtimes[] = {
    {"Linux desktop", "/bin/aurora-app", "/usr/bin/aurora-app", NULL},
    {"Windows apps", "/usr/bin/wine", "/usr/bin/wine64", "wine"},
    {"Windows installers", "/usr/bin/msiexec", "/usr/bin/msiexec-stable", "wine"},
    {"Flatpak", "/usr/bin/flatpak", NULL, "flatpak"},
    {"AppImage via FUSE", "/bin/fusermount3", "/usr/bin/fusermount", "fuse3"},
    {"X11 apps", "/usr/bin/Xwayland", "/usr/bin/Xorg", "xwayland"},
};
#define COUNT(a) ((int)(sizeof(a)/sizeof((a)[0])))
static const char *found[COUNT(runtimes)];
static const char *const tabs[] = {"Recovery", "Drivers", "Apps"};

static bool first_line(const char *path, char *text, size_t cap) {
    text[0] = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) return false;
    ssize_t n = read(fd, text, cap - 1); close(fd);
    if (n <= 0) return false;
    text[n] = 0; text[strcspn(text, "\r\n")] = 0;
    for (char *p = text; *p; ++p) if ((unsigned char)*p < 32) *p = ' ';
    return text[0] != 0;
}
static bool runnable(const char *path) {
    struct stat st;
    return path && !stat(path, &st) && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}
static void inventory(const char *dir, const char *kind, const char *driver) {
    DIR *d = opendir(dir); if (!d) return;
    struct dirent *entry;
    while (ndev < COUNT(devices) && (entry = readdir(d))) {
        const char *name = entry->d_name;
        if (name[0] == '.' || !strcmp(name, "lo") || !strcmp(name, "version")) continue;
        char path[512], value[384];
        snprintf(path, sizeof path, "%s/%s/%s", dir, name, driver);
        ssize_t n = readlink(path, value, sizeof value - 1);
        struct device *v = &devices[ndev++];
        snprintf(v->name, sizeof v->name, "%s  %.36s", kind, name);
        if (n > 0) {
            value[n] = 0;
            const char *leaf = strrchr(value, '/');
            snprintf(v->binding, sizeof v->binding, "Driver  %.80s", leaf ? leaf + 1 : value);
        } else {
            snprintf(path, sizeof path, "%s/%s/operstate", dir, name);
            if (first_line(path, value, sizeof value)) snprintf(v->binding, sizeof v->binding, "Link  %.80s", value);
            else strcpy(v->binding, "Device present, driver name unavailable");
        }
    }
    closedir(d);
}
static void scan(void) {
    struct utsname u;
    if (!uname(&u)) snprintf(version, sizeof version, "%.60s  %.58s", u.release, u.machine);
    else strcpy(version, "Version unavailable");
    scheduled = recovery_requested();
    minimal = getenv("NEXUS_SAFE_SESSION") && !strcmp(getenv("NEXUS_SAFE_SESSION"), "1");
    if (!first_line("/proc/sys/kernel/nexus_crash_dir", archive, sizeof archive) ||
        (strcmp(archive, "/var/log/nexus-crash") && strcmp(archive, "/nexus/crash")))
        strcpy(archive, !access("/var/log/nexus-crash", F_OK) ? "/var/log/nexus-crash" : "/nexus/crash");
    char path[128]; snprintf(path, sizeof path, "%s/LATEST", archive);
    first_line(path, latest, sizeof latest);
    ndev = 0;
    inventory("/sys/bus/pci/devices", "PCI", "driver");
    inventory("/sys/class/drm", "Display", "device/driver");
    inventory("/sys/class/net", "Network", "device/driver");
    first_line("/proc/asound/cards", audio, sizeof audio);
    int n = 0;
    for (int i = 0; i < COUNT(runtimes); ++i) {
        const struct runtime *p = &runtimes[i];
        found[i] = runnable(p->binary) ? p->binary : runnable(p->alternative) ? p->alternative : NULL;
        if (i == 4 && access("/dev/fuse", F_OK)) found[i] = NULL;
        if (found[i]) n++;
    }
    printf("[64] SYSTEM HEALTH safe=%d next=%d report=%d devices=%d runtimes=%d\n",
           minimal, scheduled, latest[0] != 0, ndev, n); fflush(stdout);
}
static void enter(void) { tab = RECOVERY; scan(); }
static void action(int id, int x, int y, int w, const char *title, const char *detail, const char *label) {
    int bw = ui_button_w(label, G_NONE);
    set_row(x, y, w, 56, title, detail, bw);
    ui_button(id, x + w - bw - 16, y + 13, bw, 30, label, G_NONE, 0);
}
static int draw(int x, int y, int w) {
    int bw = ui_button_w("Refresh", G_REFRESH);
    ui_segments(UI_ID(TAB, 0), x, y, w - bw - 12, 32, tabs, COUNT(tabs), tab);
    ui_button(UI_ID(REFRESH, 0), x + w - bw, y, bw, 32, "Refresh", G_REFRESH, 0);
    y += 48;
    if (tab == RECOVERY) {
        ui_card(x, y, w, 70);
        set_badge(x + 16, y + 16, 38, minimal ? G_SHIELD : G_ACTIVITY, minimal ? 0xD78A30 : 0x3180D5);
        ui_txt_fit(x + 68, y + 25, w - 84, minimal ? "Safe Mode" : "Normal startup", 16, 1, UI_TEXT);
        ui_txt_fit(x + 68, y + 46, w - 84, version, 12, 0, UI_SUB); y += 86;
        y = set_head(x, y, w, "Desktop recovery", "Safe Mode skips login items, cloud sync and Android startup for one desktop session. Your files and password stay unchanged.");
        ui_card(x, y, w, 112);
        action(UI_ID(SAFE, 0), x, y, w, "Next startup", scheduled ? "Safe Mode requested" : "Normal unless a new kernel panic is reported", scheduled ? "Cancel request" : "Use Safe Mode");
        set_line(x, y + 56, w);
        action(UI_ID(STARTUP, 0), x, y + 56, w, "Login items", "Disable a program that stops the desktop starting", "Review");
        y += 128;
        y = set_head(x, y, w, "Crash recovery", latest[0] ? latest : "No previous kernel crash report is available.");
        ui_card(x, y, w, 168);
        action(UI_ID(REPORTS, 0), x, y, w, "Local reports", archive, "Open folder"); set_line(x, y + 56, w);
        action(UI_ID(DISKS, 0), x, y + 56, w, "Disk Utility", "Inspect the system volume and free space", "Open"); set_line(x, y + 112, w);
        action(UI_ID(UPDATES, 0), x, y + 112, w, "System updates", "Check for fixes and review the installed version", "Updates");
        return set_note(x, y + 182, w, G_INFO, UI_SUB, "For a full restore or factory reset, shut down the VM first and use the recovery tool on the host. Keep the original disk until you have checked the new copy.");
    }
    if (tab == DRIVERS) {
        y = set_head(x, y, w, "Driver Manager", "Devices reported by the kernel. Built-in drivers ship with the system. Firmware packages are managed in Software.");
        if (ndev || audio[0]) {
            ui_card(x, y, w, (ndev + !!audio[0]) * 50);
            for (int i = 0; i < ndev; i++, y += 50) {
                if (i) set_line(x, y, w);
                set_row(x, y, w, 50, devices[i].name, devices[i].binding, 0);
            }
            if (audio[0]) { if (ndev) set_line(x, y, w); set_row(x, y, w, 50, "Audio", audio, 0); y += 50; }
        } else y = set_note(x, y, w, G_INFO, UI_SUB, "No device entries available. Refresh after reconnecting a device.");
        y += 16; ui_card(x, y, w, 280);
        action(UI_ID(FIRMWARE, 0), x, y, w, "Firmware packages", "Search the configured software sources", "Find firmware");
        set_line(x, y + 56, w); action(UI_ID(UPDATES, 1), x, y + 56, w, "Kernel and drivers", "Review available updates", "Updates");
        set_line(x, y + 112, w); action(UI_ID(DISPLAY, 0), x, y + 112, w, "Display", "Resolution and scaling", "Displays");
        set_line(x, y + 168, w); action(UI_ID(NET, 0), x, y + 168, w, "Network adapters", "Connections and addresses", "Network");
        set_line(x, y + 224, w); action(UI_ID(SOUND, 0), x, y + 224, w, "Audio devices", "Inputs and outputs", "Sound");
        return y + 280;
    }
    y = set_head(x, y, w, "App Compatibility", "These checks look for installed tools. Individual apps and games may have additional requirements.");
    ui_card(x, y, w, COUNT(runtimes) * 56);
    for (int i = 0; i < COUNT(runtimes); ++i, y += 56) {
        if (i) set_line(x, y, w);
        const char *detail = found[i] ? found[i] : "Required tool unavailable";
        if (!found[i] && runtimes[i].package) action(UI_ID(PACKAGES, i), x, y, w, runtimes[i].title, detail, "Find package");
        else { set_row(x, y, w, 56, runtimes[i].title, detail, 32); ui_glyph(found[i] ? G_CHECK_CIRCLE : G_WARN, x + w - 40, y + 18, 20, found[i] ? 0x36C68C : 0xE8AD50); }
    }
    return set_note(x, y + 16, w, G_INFO, UI_SUB, "Windows programs use Wine. For a missing tool, review its package and permissions in Software. Refresh this page after installing.");
}
static void choose(int n) {
    if (n < 0 || n >= COUNT(tabs)) return;
    tab = n; settings_redraw(); printf("[64] SYSTEM HEALTH tab=%s\n", tabs[n]); fflush(stdout);
}
static bool key(uint32_t sym, unsigned mods, const char *utf8) {
    (void)mods; (void)utf8;
    if (sym == XKB_KEY_Left || sym == XKB_KEY_Right) { choose((tab + (sym == XKB_KEY_Right ? 1 : 2)) % 3); return true; }
    if (sym == XKB_KEY_F5) { scan(); settings_redraw(); return true; }
    return false;
}
static void click(int id, int x, int y) {
    (void)x; (void)y; bool ok = true;
    int i = UI_INDEX(id);
    switch (UI_KIND(id)) {
    case TAB: choose(i); return;
    case REFRESH: scan(); settings_redraw(); return;
    case SAFE:
        if (!recovery_set(!scheduled)) { settings_message("Could not save the startup choice. Check free space and permissions."); return; }
        scan(); settings_message(scheduled ? "Safe Mode will start after the next restart" : "Safe Mode request cancelled"); settings_redraw(); return;
    case STARTUP: ok = app_start_aurora("settings", "startup"); break;
    case DISKS: ok = app_start_aurora("diskutil", NULL); break;
    case REPORTS:
        if (access(archive, R_OK | X_OK)) { settings_message("No accessible crash folder on this disk"); return; }
        ok = app_start_aurora("files", archive); break;
    case UPDATES: ok = app_start_aurora("software", "--updates"); break;
    case FIRMWARE: ok = app_start_aurora("software", "firmware"); break;
    case PACKAGES: if (i < COUNT(runtimes) && runtimes[i].package) ok = app_start_aurora("software", runtimes[i].package); break;
    case DISPLAY: ok = app_start_aurora("settings", "displays"); break;
    case NET: ok = app_start_aurora("network", NULL); break;
    case SOUND: ok = app_start_aurora("settings", "sound"); break;
    }
    if (!ok) settings_message("Could not open the requested application");
}
const struct settings_page settings_health = {
    "health", "System Health", G_ACTIVITY, 0x49B89B,
    "safe mode recovery crash reports drivers firmware reset restore compatibility linux windows wine apps",
    enter, NULL, draw, NULL, click, NULL, key, NULL
};
