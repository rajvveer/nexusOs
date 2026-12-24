/* Software: find, install, remove and update Debian packages.
 *
 * Reading (catalogue search, installed list, available updates, descriptions) runs as the user: apt-cache, dpkg-query,
 * apt list. Changes run /usr/lib/nexus/nexus-pkg-helper through sudo with the password typed into the window, so
 * sudoers (group sudo) and PAM decide; the helper reports apt's progress (APT::Status-Fd) on stdout and its log on
 * stderr. A change that runs is finished even when the window is closed.
 * The Updates page starts with NexusOS itself: what nexus-update found (aurora_update.h), Download, Install and restart.
 * /usr/bin/nexus-software starts "aurora-app software". "[64] SOFTWARE ..." lines on stdout: tests/test_x64_software.py. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "aurora_update.h"
#include "../../kernel/window.h"

enum tab { EXPLORE, INSTALLED, UPDATES };
enum { C_ALL = -1, C_GRAPHICS, C_MEDIA, C_NET, C_OFFICE, C_GAMES, C_CODE, C_SYSTEM, C_COUNT };
static const struct { const char* name; int glyph; uint32_t tint; } categories[C_COUNT] = {
    {"Graphics", G_PALETTE, 0xBF5AF2}, {"Music and video", G_MUSIC, 0xFF375F}, {"Internet", G_GLOBE, 0x0A84FF}, {"Office", G_TEXT, 0xFF9F0A}, {"Games", G_GAME, 0x30D158}, {"Development", G_TERMINAL, 0x40C8E0}, {"System tools", G_GEAR, 0x8E8E93}};
/* Shown on the Explore page when the catalogue has them. */
static const struct feature { const char *name, *label, *text; int category; } features[] = {
    {"gimp", "GIMP", "Edit and retouch photos", C_GRAPHICS}, {"vlc", "VLC", "Plays almost every video and sound file", C_MEDIA}, {"thunderbird", "Thunderbird", "E-mail, contacts and calendars", C_NET},
    {"inkscape", "Inkscape", "Vector drawing and logos", C_GRAPHICS}, {"supertuxkart", "SuperTuxKart", "3D kart racing", C_GAMES}, {"audacity", "Audacity", "Record and edit sound", C_MEDIA},
    {"krita", "Krita", "Digital painting", C_GRAPHICS}, {"keepassxc", "KeePassXC", "Password manager", C_NET}, {"git", "Git", "Version control", C_CODE},
    {"kdenlive", "Kdenlive", "Cut and edit video", C_MEDIA}, {"blender", "Blender", "3D modelling and animation", C_GRAPHICS}, {"calibre", "calibre", "Manage and read e-books", C_OFFICE},
    {"darktable", "darktable", "Develop raw photos", C_GRAPHICS}, {"mpv", "mpv", "Small, fast video player", C_MEDIA}, {"obs-studio", "OBS Studio", "Record and stream", C_MEDIA},
    {"transmission-gtk", "Transmission", "BitTorrent downloads", C_NET}, {"filezilla", "FileZilla", "FTP and SFTP transfers", C_NET}, {"hexchat", "HexChat", "Chat over IRC", C_NET},
    {"libreoffice", "LibreOffice", "Documents, tables and slides", C_OFFICE}, {"gnumeric", "Gnumeric", "A light spreadsheet", C_OFFICE}, {"okular", "Okular", "PDF and document viewer", C_OFFICE}, {"focuswriter", "FocusWriter", "Writing without distraction", C_OFFICE},
    {"openttd", "OpenTTD", "Build a transport company", C_GAMES}, {"wesnoth", "Battle for Wesnoth", "Turn-based fantasy strategy", C_GAMES}, {"0ad", "0 A.D.", "Ancient warfare strategy", C_GAMES}, {"gnome-chess", "Chess", "Play against the computer", C_GAMES}, {"scummvm", "ScummVM", "Classic adventure games", C_GAMES},
    {"build-essential", "Build tools", "C and C++ compilers, make", C_CODE}, {"nodejs", "Node.js", "Run JavaScript programs", C_CODE}, {"python3-pip", "Python and pip", "Python and its packages", C_CODE}, {"geany", "Geany", "Small code editor", C_CODE}, {"meld", "Meld", "Compare files and folders", C_CODE}, {"sqlitebrowser", "DB Browser", "Look into SQLite databases", C_CODE},
    {"htop", "htop", "Processes in the terminal", C_SYSTEM}, {"tmux", "tmux", "Several terminals in one", C_SYSTEM}, {"baobab", "Disk Usage", "What takes up the space", C_SYSTEM}, {"bleachbit", "BleachBit", "Free disk space", C_SYSTEM}, {"fastfetch", "fastfetch", "System facts in the terminal", C_SYSTEM}, {"ripgrep", "ripgrep", "Search in files, very fast", C_SYSTEM}};
#define FEATURES ((int)(sizeof(features) / sizeof(*features)))

struct item { char name[96], version[64], summary[160], old[64]; bool installed; int rank; };
struct installed { char name[96], version[64], summary[160]; bool app; };
static struct item* items; static int item_count, room, at = -1;
static struct installed* inst; static int inst_count, app_count, update_count = -1;
static bool feature_there[FEATURES], catalogue, all_packages, detail, log_open, strip; static int category = C_ALL;
static enum tab tab = EXPLORE; static struct ui_edit search; static char searched[96]; static uint64_t search_at;
static struct item sel; static char about[6000], homepage[160], section[64], maintainer[128]; static long size_download, size_disk;
static struct ui_scroll scroll, log_scroll; static int win_w, win_h, total, log_total;
static char message[256], log_text[16384]; static bool message_bad; static uint64_t told_at; static size_t log_size; static int progress;
static char op[16], args[8][96], op_label[96]; static int arg_count;
static pid_t job_pid = -1; static int job_out = -1, job_err = -1; static char status_line[512]; static size_t status_len;
enum { TAB = 1, CATEGORY, FIND, ROW, BACK, PRIMARY, CHECK, SCOPE, BAR, STRIP_LOG, STRIP_CLOSE, LOG_BAR, CORE };
static int mark[8][2];   /* control centres for the log: primary, search, row 0, tab 1, tab 2, check, password button, NexusOS */
enum { M_PRIMARY, M_SEARCH, M_ROW, M_TAB1, M_TAB2, M_CHECK, M_AUTH, M_CORE };
static struct aurora_update core; static uint64_t core_at;   /* NexusOS itself */
static bool core_waits(void) { return core.status == UPDATE_AVAILABLE || core.status == UPDATE_READY || core.status == UPDATE_INSTALLED; }

static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* fmt, ...) { va_list ap; va_start(ap, fmt); printf("[64] SOFTWARE "); vprintf(fmt, ap); printf("\n"); va_end(ap); fflush(stdout); }
static void tell(bool bad, const char* text) { snprintf(message, sizeof(message), "%s", text); message_bad = bad; strip = true; told_at = app_ms(); app_redraw(); }
static bool valid_name(const char* s) {
    if (!*s || strlen(s) >= 96 || s[0] == '-') return false;
    for (const char* p = s; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("+.-:", *p))) return false;
    return true;
}
static const struct feature* feature_of(const char* name) { for (int i = 0; i < FEATURES; i++) if (!strcmp(features[i].name, name)) return &features[i]; return NULL; }
static const char* label_of(const char* name) { const struct feature* f = feature_of(name); return f ? f->label : name; }
static const struct installed* find_installed(const char* name) { for (int i = 0; i < inst_count; i++) if (!strcmp(inst[i].name, name)) return &inst[i]; return NULL; }
static bool have_catalogue(void) { glob_t g; bool any = !glob("/var/lib/apt/lists/*_Packages*", GLOB_NOSORT, NULL, &g) && g.gl_pathc; globfree(&g); return any; }

/* ---- read-only queries, one child each; starting a kind again replaces the one that runs ---- */
enum query { Q_INSTALLED, Q_APPS, Q_FEATURED, Q_SEARCH, Q_UPDATES, Q_DETAILS, Q_SIMULATE, Q_COUNT };
static struct { pid_t pid; int fd; char* buf; size_t size, cap; } queries[Q_COUNT];
static void drop_query(enum query kind) { if (queries[kind].pid > 0) { kill(queries[kind].pid, SIGTERM); waitpid(queries[kind].pid, NULL, 0); close(queries[kind].fd); } queries[kind].pid = 0; queries[kind].fd = -1; queries[kind].size = 0; }
static void query(enum query kind, const char* const* argv) {
    drop_query(kind); int p[2]; if (pipe2(p, O_CLOEXEC)) return;
    pid_t pid = fork(); if (pid < 0) { close(p[0]); close(p[1]); return; }
    if (!pid) { dup2(p[1], 1); int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 0); dup2(null, 2); } setenv("LC_ALL", "C.UTF-8", 1); execvp(argv[0], (char* const*)argv); _exit(127); }
    close(p[1]); fcntl(p[0], F_SETFL, O_NONBLOCK); queries[kind].fd = p[0]; queries[kind].pid = pid;
}
static void ask_installed(void) {
    query(Q_INSTALLED, (const char*[]){"dpkg-query", "-W", "-f", "${db:Status-Abbrev}\t${Package}\t${Version}\t${binary:Summary}\n", NULL});
    query(Q_APPS, (const char*[]){"grep", "-l", "-s", "-r", "--include=*.list", "^/usr/share/applications/.*\\.desktop$", "/var/lib/dpkg/info", NULL});
}
static void ask_updates(void) { query(Q_UPDATES, (const char*[]){"apt", "list", "--upgradable", NULL}); }
static void ask_featured(void) {
    catalogue = have_catalogue(); if (!catalogue) return;
    char regex[1200] = "^("; for (int i = 0; i < FEATURES; i++) { size_t n = strlen(regex); snprintf(regex + n, sizeof(regex) - n, "%s%s", i ? "|" : "", features[i].name); }
    strcat(regex, ")$"); query(Q_FEATURED, (const char*[]){"apt-cache", "search", "--names-only", "--", regex, NULL});
}
/* The typed words as fixed regular expressions; apt-cache wants all of them in the name or the description. */
static bool ask_search(void) {
    static char words[6][96]; const char* argv[12] = {"apt-cache", "search", "--"}; int n = 3, w = 0; search_at = 0; snprintf(searched, sizeof(searched), "%.95s", search.text);
    for (const char* s = search.text; *s && w < 6;) {
        size_t l = 0; for (; *s && *s != ' '; s++) { char c = *s >= 'A' && *s <= 'Z' ? *s + 32 : *s; if (l > 90 || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || strchr("+.-", c))) continue; if (c == '+' || c == '.') words[w][l++] = '\\'; words[w][l++] = c; }
        while (*s == ' ') s++;
        words[w][l] = 0; if (l) argv[n++] = words[w++];
    }
    argv[n] = NULL; if (!w) return false;
    query(Q_SEARCH, argv); return true;
}
static void add_item(const char* name, const char* version, const char* summary, const char* old, bool installed, int rank) {
    if (item_count == room) { int r = room ? room * 2 : 256; struct item* p = realloc(items, (size_t)r * sizeof(*p)); if (!p) return; items = p; room = r; }
    struct item* it = &items[item_count++]; memset(it, 0, sizeof(*it)); snprintf(it->name, sizeof(it->name), "%s", name); snprintf(it->version, sizeof(it->version), "%s", version); snprintf(it->summary, sizeof(it->summary), "%s", summary); snprintf(it->old, sizeof(it->old), "%s", old); it->installed = installed; it->rank = rank;
}
static int by_rank(const void* a, const void* b) { const struct item *x = a, *y = b; return x->rank != y->rank ? (x->rank < y->rank ? -1 : 1) : strcmp(x->name, y->name); }
static void list_installed(void) {
    item_count = 0; at = -1;
    for (int i = 0; i < inst_count; i++) if (search.text[0] ? strcasestr(inst[i].name, search.text) || strcasestr(label_of(inst[i].name), search.text) : all_packages || inst[i].app) add_item(inst[i].name, inst[i].version, inst[i].summary, "", true, 0);
}
static void list_features(void) { item_count = 0; at = -1; for (int i = 0; i < FEATURES; i++) if (feature_there[i] && (category < 0 || features[i].category == category)) add_item(features[i].name, "", features[i].text, "", find_installed(features[i].name) != NULL, 0); }
static void list_again(void) { if (tab == INSTALLED) list_installed(); else if (tab == EXPLORE && !search.text[0]) list_features(); else if (tab == EXPLORE) for (int i = 0; i < item_count; i++) { const struct installed* in = find_installed(items[i].name); items[i].installed = in != NULL; snprintf(items[i].version, sizeof(items[i].version), "%s", in ? in->version : ""); } }
static void read_details(char* text) {
    char* desc = NULL; about[0] = 0;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n'); if (next) *next++ = 0; if (!*line) break;
        if (!strncmp(line, "Version: ", 9) && !sel.installed) snprintf(sel.version, sizeof(sel.version), "%s", line + 9); else if (!strncmp(line, "Size: ", 6)) size_download = atol(line + 6); else if (!strncmp(line, "Installed-Size: ", 16)) size_disk = atol(line + 16) * 1024;
        else if (!strncmp(line, "Homepage: ", 10)) snprintf(homepage, sizeof(homepage), "%s", line + 10); else if (!strncmp(line, "Section: ", 9)) snprintf(section, sizeof(section), "%s", line + 9);
        else if (!strncmp(line, "Maintainer: ", 12)) { snprintf(maintainer, sizeof(maintainer), "%s", line + 12); char* mail = strstr(maintainer, " <"); if (mail) *mail = 0; }
        else if (!strncmp(line, "Description", 11) && strncmp(line, "Description-md5", 15)) {
            char* colon = strchr(line, ':'); if (!colon) continue; if (!sel.summary[0]) snprintf(sel.summary, sizeof(sel.summary), "%s", colon + 1 + (colon[1] == ' '));
            desc = about; bool fresh = true;
            while (next && *next == ' ') {
                char* l = next; next = strchr(l, '\n'); if (next) *next++ = 0; l++; size_t have = strlen(desc), left = sizeof(about) - have; if (left < 8) break;
                if (!strcmp(l, ".")) { if (have) snprintf(desc + have, left, "\n\n"); fresh = true; continue; }
                bool item = l[0] == ' ' || l[0] == '*' || l[0] == '-'; while (*l == ' ') l++; snprintf(desc + have, left, "%s%s", fresh ? "" : item ? "\n" : " ", l); fresh = false;
            }
        }
    }
}
static void start_job(const char* password);
static void ask_password(void) {
    static const struct { const char *op, *title, *what, *yes; } texts[] = {{"install", "Install %s?", "It is downloaded from the Debian servers together with the packages it needs.", "Install"}, {"remove", "Remove %s?", "", "Remove"},
        {"update", "Look for updates?", "Downloads the current list of software from the Debian servers.", "Continue"}, {"upgrade", "Install all updates?", "Programs that are open keep their old version until they are started again.", "Update all"},
        {"system-download", "Download NexusOS %s?", "Only downloads and checks it. Nothing changes until you install it.", "Download"}, {"system-upgrade", "Install NexusOS %s?", "The computer restarts to start the new version: save your work first. If it does not start, the version you have now comes back by itself.", "Install and restart"}};
    char title[160], text[700]; int k = 0; while (k < 5 && strcmp(texts[k].op, op)) k++;
    snprintf(title, sizeof(title), k == 0 ? "Install %s?" : k == 1 ? "Remove %s?" : k == 4 ? "Download NexusOS %s?" : k == 5 ? "Install NexusOS %s?" : "%s", k < 2 || k > 3 ? op_label : texts[k].title);
    char others[400] = "", *sim = queries[Q_SIMULATE].buf; int more = 0;
    if (k == 1 && sim) for (char* l = strstr(sim, "Remv "); l; l = strstr(l + 5, "\nRemv ")) { if (*l == '\n') l++; char name[96]; if (sscanf(l + 5, "%95[^ ]", name) != 1 || !strcmp(name, args[0])) continue; size_t n = strlen(others); if (more++ < 6) snprintf(others + n, sizeof(others) - n, "%s%s", n ? ", " : "", name); }
    if (more) { char tail[32] = ""; if (more > 6) snprintf(tail, sizeof(tail), " and %d more", more - 6); snprintf(text, sizeof(text), "This also removes %d package%s that need%s it: %s%s.\n\nType your password to allow it.", more, more == 1 ? "" : "s", more == 1 ? "s" : "", others, tail); }
    else snprintf(text, sizeof(text), "%s%sType your password to allow it.", texts[k].what, texts[k].what[0] ? "\n\n" : "");
    ui_ask_secret(title, text, texts[k].yes, k == 1 ? UI_DANGER : 0, start_job); say("ASK op=%s", op);
}
static void finished(enum query kind, char* text) {
    if (kind == Q_INSTALLED) {
        inst_count = 0; free(inst); inst = NULL; int cap = 0;
        for (char *save = NULL, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char* f[4] = {line, NULL, NULL, NULL}; for (int k = 1; k < 4; k++) { f[k] = f[k - 1] ? strchr(f[k - 1], '\t') : NULL; if (f[k]) *f[k]++ = 0; }
            if (!f[3] || strncmp(f[0], "ii", 2)) continue;
            if (inst_count == cap) { cap = cap ? cap * 2 : 512; struct installed* g = realloc(inst, (size_t)cap * sizeof(*inst)); if (!g) break; inst = g; }
            struct installed* p = &inst[inst_count++]; p->app = false; snprintf(p->name, 96, "%s", f[1]); snprintf(p->version, 64, "%s", f[2]); snprintf(p->summary, 160, "%s", f[3]);
        }
        say("INSTALLED count=%d", inst_count); if (detail) { const struct installed* in = find_installed(sel.name); sel.installed = in != NULL; if (in) snprintf(sel.version, sizeof(sel.version), "%s", in->version); }
        if (queries[Q_APPS].buf && queries[Q_APPS].pid <= 0) goto apps;
        list_again();
    } else if (kind == Q_APPS) {
    apps: app_count = 0;   /* packages with a program menu entry: /var/lib/dpkg/info/NAME[:ARCH].list */
        if (queries[Q_APPS].buf) for (char* line = queries[Q_APPS].buf; line && *line;) {
            char* end = strchr(line, '\n'); size_t n = end ? (size_t)(end - line) : strlen(line); const char* name = memrchr(line, '/', n); if (name++ && n) { char s[96]; snprintf(s, sizeof(s), "%.*s", (int)(line + n - name), name); s[strcspn(s, ":")] = 0; size_t l = strlen(s); if (l > 5 && !strcmp(s + l - 5, ".list")) s[l - 5] = 0; for (int i = 0; i < inst_count; i++) if (!strcmp(inst[i].name, s) && !inst[i].app) { inst[i].app = true; app_count++; break; } }
            line = end ? end + 1 : NULL;
        }
        list_again();
    } else if (kind == Q_FEATURED) {
        memset(feature_there, 0, sizeof(feature_there)); for (char *save = NULL, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) { char* dash = strstr(line, " - "); if (dash) *dash = 0; for (int i = 0; i < FEATURES; i++) if (!strcmp(features[i].name, line)) feature_there[i] = true; }
        if (tab == EXPLORE && !search.text[0]) list_features();
    } else if (kind == Q_SEARCH && tab == EXPLORE) {
        item_count = 0; at = -1; scroll.target = scroll.pos = 0; char first[96]; snprintf(first, sizeof(first), "%.*s", (int)strcspn(searched, " "), searched); size_t fl = strlen(first);
        for (char *save = NULL, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char* dash = strstr(line, " - "); if (!dash) continue; *dash = 0; const struct installed* in = find_installed(line); bool lib = !strncmp(line, "lib", 3) && strncmp(line, "libreoffice", 11);
            int rank = !strcasecmp(line, first) ? 0 : feature_of(line) && (strcasestr(label_of(line), first) || strcasestr(line, first)) ? 1 : !strncasecmp(line, first, fl) ? 2 : strcasestr(line, first) ? 4 : 6; if (rank && lib) rank += 5; if (rank && strstr(line, "-dev")) rank += 3;
            add_item(line, in ? in->version : "", dash + 3, "", in != NULL, rank);
        }
        if (item_count > 1) qsort(items, (size_t)item_count, sizeof(*items), by_rank);
        if (item_count > 400) item_count = 400;
        say("SEARCH query=%s results=%d", searched, item_count);
    } else if (kind == Q_UPDATES) {
        if (tab == UPDATES) { item_count = 0; at = -1; } update_count = 0;
        for (char *save = NULL, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char name[96], suite[96], version[64], arch[32], old[64]; if (sscanf(line, "%95[^/]/%95s %63s %31s [upgradable from: %63[^]]]", name, suite, version, arch, old) != 5) continue;
            update_count++; const struct installed* in = find_installed(name); if (tab == UPDATES) add_item(name, version, in ? in->summary : suite, old, true, 0);
        }
        say("UPDATES count=%d", update_count);
    } else if (kind == Q_DETAILS) read_details(text);
    else if (kind == Q_SIMULATE) ask_password();
    app_redraw();
}
static bool query_events(void) {
    bool any = false;
    for (int k = 0; k < Q_COUNT; k++) {
        if (queries[k].pid <= 0) continue;
        for (;;) {
            if (queries[k].size + 8192 + 1 > queries[k].cap) { size_t cap = queries[k].cap ? queries[k].cap * 2 : 65536; char* g = cap > (64U << 20) ? NULL : realloc(queries[k].buf, cap); if (!g) break; queries[k].buf = g; queries[k].cap = cap; }
            ssize_t n = read(queries[k].fd, queries[k].buf + queries[k].size, 8192); if (n > 0) { queries[k].size += (size_t)n; continue; }
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) goto next;
            break;
        }
        close(queries[k].fd); queries[k].fd = -1; waitpid(queries[k].pid, NULL, 0); queries[k].pid = 0; queries[k].buf[queries[k].size] = 0; finished((enum query)k, queries[k].buf); any = true;
    next:;
    }
    return any;
}

/* ---- changes: one job at a time ---- */
static void log_append(const char* data, size_t n) {
    const size_t limit = sizeof(log_text) - 1; if (n >= limit) { data += n - limit; n = limit; log_size = 0; }
    if (n > limit - log_size) { size_t drop = n - (limit - log_size); memmove(log_text, log_text + drop, log_size - drop); log_size -= drop; }
    memcpy(log_text + log_size, data, n); log_size += n; log_text[log_size] = 0; log_scroll.target = 1e9;
}
static void start_job(const char* password) {
    if (!password || job_pid > 0) return;
    int in[2], out[2], err[2]; if (pipe2(in, O_CLOEXEC)) return;
    if (pipe2(out, O_CLOEXEC)) { close(in[0]); close(in[1]); return; }
    if (pipe2(err, O_CLOEXEC)) { close(in[0]); close(in[1]); close(out[0]); close(out[1]); return; }
    char* argv[20]; int n = 0; argv[n++] = "sudo"; argv[n++] = "-S"; argv[n++] = "-k"; argv[n++] = "-p"; argv[n++] = ""; argv[n++] = "/usr/lib/nexus/nexus-pkg-helper"; argv[n++] = op; for (int i = 0; i < arg_count; i++) argv[n++] = args[i]; argv[n] = NULL;
    pid_t pid = fork(); if (pid < 0) { tell(true, "The package manager could not be started."); return; }
    if (!pid) { dup2(in[0], 0); dup2(out[1], 1); dup2(err[1], 2); setenv("LC_ALL", "C.UTF-8", 1); execv("/usr/bin/sudo", argv); _exit(127); }
    close(in[0]); close(out[1]); close(err[1]); char secret[1100]; int len = snprintf(secret, sizeof(secret), "%s\n", password); if (len > 0 && write(in[1], secret, (size_t)len) < 0) {} close(in[1]); explicit_bzero(secret, sizeof(secret));
    job_out = out[0]; job_err = err[0]; fcntl(job_out, F_SETFL, O_NONBLOCK); fcntl(job_err, F_SETFL, O_NONBLOCK); job_pid = pid; progress = 0; log_size = 0; log_text[0] = 0; status_len = 0;
    say("JOB start op=%s count=%d first=%s", op, arg_count, arg_count ? args[0] : "-"); char line[160];
    if (!strcmp(op, "install")) snprintf(line, sizeof(line), "Installing %s...", op_label); else if (!strcmp(op, "remove")) snprintf(line, sizeof(line), "Removing %s...", op_label); else if (!strncmp(op, "system-", 7)) snprintf(line, sizeof(line), "%s NexusOS %s...", !strcmp(op, "system-upgrade") ? "Installing" : "Downloading", op_label); else snprintf(line, sizeof(line), "%s", !strcmp(op, "update") ? "Getting the list of software..." : "Installing updates...");
    tell(false, line);
}
static void status_input(const char* line) {   /* dlstatus:N:PERCENT:text  pmstatus:PKG:PERCENT:text  pmerror:PKG:PERCENT:text */
    char kind[16], rest[400]; if (sscanf(line, "%15[^:]:%399[^\n]", kind, rest) != 2) return;
    char* a = strchr(rest, ':'); if (!a) return; char* b = strchr(a + 1, ':'); if (!b) return; *b = 0; double pct = atof(a + 1); bool load = !strcmp(kind, "dlstatus");
    if (load || !strcmp(kind, "pmstatus")) { int p = !strcmp(op, "update") || !strcmp(op, "system-download") ? (int)pct : load ? (int)(pct * 0.3) : 30 + (int)(pct * 0.7); if (p > progress) progress = p > 100 ? 100 : p; if (b[1]) snprintf(message, sizeof(message), "%s", b + 1); say("PROGRESS %d %s", progress, kind); }
    else if (!strcmp(kind, "pmerror")) { snprintf(message, sizeof(message), "%s", b + 1); message_bad = true; }
}
static bool core_look(void) {   /* the state nexus-update leaves; true: it changed */
    struct aurora_update before = core; aurora_update_read(&core); core_at = app_ms(); if (!memcmp(&before, &core, sizeof(core))) return false;
    say("CORE status=%d activity=%d percent=%d running=%s version=%s error=%d", core.status, core.activity, core.percent, core.running[0] ? core.running : "-", core.version[0] ? core.version : "-", core.error_code); return true;
}
static bool job_events(void) {
    if (job_pid <= 0) return false;
    char data[4096]; bool any = false; ssize_t n;
    while (job_out >= 0) { n = read(job_out, data, sizeof(data)); if (n > 0) { any = true; for (ssize_t i = 0; i < n; i++) { if (data[i] == '\n' || status_len == sizeof(status_line) - 1) { status_line[status_len] = 0; status_input(status_line); status_len = 0; } else status_line[status_len++] = data[i]; } } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) break; else { close(job_out); job_out = -1; } }
    while (job_err >= 0) { n = read(job_err, data, sizeof(data)); if (n > 0) { any = true; log_append(data, (size_t)n); } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) break; else { close(job_err); job_err = -1; } }
    if (job_out >= 0 || job_err >= 0) return any;
    int status; if (waitpid(job_pid, &status, WNOHANG) != job_pid) return any;
    job_pid = -1; int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status); char line[200];
    bool auth = strstr(log_text, "incorrect password") || strstr(log_text, "no password was provided") || strstr(log_text, "Sorry, try again"), denied = strstr(log_text, "not in the sudoers") || strstr(log_text, "not allowed to execute");
    bool offline = strstr(log_text, "Could not resolve") || strstr(log_text, "Temporary failure resolving") || strstr(log_text, "Could not connect") || strstr(log_text, "Network is unreachable");
    say("JOB done op=%s status=%d auth=%d denied=%d", op, code, auth, denied); progress = 100; core_look();
    if (!strncmp(op, "system-", 7) && !auth && !denied) {   /* nexus-update says itself what is wrong (pmerror) */
        if (code) { snprintf(line, sizeof(line), "%.190s", message_bad ? message : "It did not work. The log tells why"); if (line[0] >= 'a' && line[0] <= 'z') line[0] -= 32; size_t n = strlen(line); if (n && line[n - 1] != '.' && line[n - 1] != ')') strcat(line, "."); tell(true, line); }
        else { snprintf(line, sizeof(line), !strcmp(op, "system-upgrade") ? "NexusOS %s is installed. The computer restarts now." : core.status == UPDATE_READY ? "NexusOS %s is ready to install." : "NexusOS is up to date.%.0s", op_label); tell(false, line); }
        return true;
    }
    if (!code && !offline) { if (!strcmp(op, "install") || !strcmp(op, "remove")) snprintf(line, sizeof(line), "%s is %s.", op_label, op[0] == 'i' ? "installed" : "removed"); else snprintf(line, sizeof(line), "%s", !strcmp(op, "update") ? "The list of software is up to date." : "All updates are installed."); if (!strcmp(op, "update") && (core.status == UPDATE_AVAILABLE || core.status == UPDATE_READY)) snprintf(line, sizeof(line), "NexusOS %s is available. The list of software is up to date.", core.version); tell(false, line); }
    else if (denied) tell(true, "Your account may not change software. Ask an administrator."); else if (auth) tell(true, "Wrong password. Nothing was changed.");
    else if (offline) tell(true, "The Debian servers cannot be reached. Check the network connection."); else if (strstr(log_text, "Unable to locate package")) tell(true, "The servers no longer have this version. Check for updates, then try again.");
    else if (strstr(log_text, "Could not get lock") || strstr(log_text, "is held by process")) tell(true, "Another program is changing software now. Try again in a moment."); else if (strstr(log_text, "enough free space")) tell(true, "There is not enough free space on the disk."); else tell(true, "It did not work. The log tells why.");
    ask_installed(); ask_featured(); ask_updates(); if (detail && !sel.installed) query(Q_DETAILS, (const char*[]){"apt-cache", "show", "--no-all-versions", "--", sel.name, NULL});
    return true;
}
static void request(const char* what, const char* name) {
    if (job_pid > 0 || ui_asking()) return;
    if (name && !valid_name(name)) return;
    snprintf(op, sizeof(op), "%s", what); arg_count = name ? 1 : 0; if (name) { snprintf(args[0], sizeof(args[0]), "%s", name); snprintf(op_label, sizeof(op_label), "%s", label_of(name)); }
    if (!strcmp(what, "remove")) query(Q_SIMULATE, (const char*[]){"apt-get", "-s", "-o", "Debug::NoLocking=1", "remove", "--", args[0], NULL}); else ask_password();
}

/* ---- pages ---- */
static void open_details(const struct item* it) {
    sel = *it; if (tab == UPDATES) { const struct installed* in = find_installed(it->name); sel.installed = in != NULL; } detail = true; about[0] = homepage[0] = section[0] = maintainer[0] = 0; size_download = size_disk = 0; scroll.pos = scroll.target = 0; const struct installed* in = find_installed(sel.name); if (in) { snprintf(sel.version, sizeof(sel.version), "%s", in->version); snprintf(sel.summary, sizeof(sel.summary), "%s", in->summary); }
    query(Q_DETAILS, sel.installed && !catalogue ? (const char*[]){"dpkg-query", "-s", sel.name, NULL} : (const char*[]){"apt-cache", "show", "--no-all-versions", "--", sel.name, NULL}); app_redraw();
}
static void show_tab(enum tab t, int cat) {
    tab = t; category = cat; detail = false; at = -1; scroll.pos = scroll.target = 0; ui_edit_set(&search, ""); searched[0] = 0; search_at = 0; item_count = 0; list_again(); if (t == UPDATES) { update_count = -1; ask_updates(); }
    app_redraw();
}
static void search_changed(bool now) {
    detail = false; scroll.pos = scroll.target = 0; if (tab == UPDATES) { tab = EXPLORE; item_count = 0; } if (tab == EXPLORE) category = C_ALL;
    if (tab == INSTALLED) list_installed(); else if (!search.text[0]) { drop_query(Q_SEARCH); searched[0] = 0; search_at = 0; list_features(); } else if (now) ask_search(); else search_at = app_ms() + 250;
    app_redraw();
}
static void set_mark(int k, int x, int y) { mark[k][0] = x; mark[k][1] = y; }
static void icon(int x, int y, int size, const char* name) {
    static const uint32_t tints[] = {0x5E8BFF, 0xBF5AF2, 0xFF6482, 0xFF9F0A, 0x34C77B, 0x35B8D6, 0x7D7AFF, 0xE0684B}; unsigned h = 5381; for (const char* p = name; *p; p++) h = h * 33 + (unsigned char)*p;
    const struct feature* f = feature_of(name); uint32_t tint = f ? categories[f->category].tint : tints[h % 8]; ui_grad(x, y, size, size, size * 24 / 100, ui_shade(tint, 8), ui_shade(tint, -28));
    char letter[2] = {name[0], 0}; const char* l = label_of(name); letter[0] = l[0] >= 'a' && l[0] <= 'z' ? l[0] - 32 : l[0]; ui_txt_c(x + size / 2, y + size / 2, letter, size * 48 / 100, 1, 0xFFFFFF);
}
static const char* bytes_text(char* out, size_t size, long bytes) { if (bytes >= 1L << 30) snprintf(out, size, "%.1f GB", (double)bytes / (1L << 30)); else if (bytes >= 1 << 20) snprintf(out, size, "%.1f MB", (double)bytes / (1 << 20)); else snprintf(out, size, "%ld KB", (bytes + 1023) / 1024); return out; }
/* NexusOS itself: the card at the top of Updates */
static void restart_now(bool yes) {   /* logind lets the user at the screen restart the computer (nexus_logind.c) */
    if (!yes) return;
    pid_t pid = fork(); if (pid < 0) { tell(true, "The restart could not be started."); return; }
    if (!pid) { if (!fork()) { execlp("dbus-send", "dbus-send", "--system", "--dest=org.freedesktop.login1", "--type=method_call", "/org/freedesktop/login1", "org.freedesktop.login1.Manager.Reboot", "boolean:false", (char*)NULL); _exit(127); } _exit(0); }
    waitpid(pid, NULL, 0); say("CORE restart"); tell(false, "The computer restarts now.");
}
static void core_act(void) {
    if (job_pid > 0 || ui_asking() || core.activity != UPDATE_IDLE) return;
    snprintf(op_label, sizeof(op_label), "%s", core.version);
    if (core.status == UPDATE_AVAILABLE || core.status == UPDATE_ROLLED_BACK) request("system-download", NULL); else if (core.status == UPDATE_READY) request("system-upgrade", NULL);
    else if (core.status == UPDATE_INSTALLED) ui_ask("Restart now?", "Open programs are closed: save your work first.", "Restart", 0, restart_now);
}
static int draw_core(int x, int y, int w) {   /* returns its bottom */
    bool mine = job_pid > 0 && !strncmp(op, "system-", 7), busy = mine || core.activity != UPDATE_IDLE; char title[160], text[600], size[32], when[48] = ""; const char* button = NULL; uint32_t tint = 0x5E5CE6; int glyph = G_ARROW_UP, tx = x + 78;
    const char* now = core.running[0] ? core.running : "an older version"; snprintf(title, sizeof(title), "NexusOS %s", core.running); text[0] = 0;
    if (core.checked > 0) { time_t t = (time_t)core.checked; struct tm tm; if (localtime_r(&t, &tm)) strftime(when, sizeof(when), "%e %B, %H:%M", &tm); }
    switch (core.status) {
    case UPDATE_NONE: glyph = G_INFO; tint = 0x64697A; snprintf(text, sizeof(text), "Check for updates also looks for a new version of the system."); break;
    case UPDATE_CURRENT: glyph = G_CHECK; tint = 0x34C759; snprintf(text, sizeof(text), "This is the newest version.%s%s%s", when[0] ? " Last looked on " : "", when + (when[0] == ' '), when[0] ? "." : ""); break;
    case UPDATE_AVAILABLE: snprintf(title, sizeof(title), "NexusOS %s is available", core.version); snprintf(text, sizeof(text), "This computer runs %s. The download is %s.", now, bytes_text(size, sizeof(size), (long)core.size)); button = "Download"; break;
    case UPDATE_READY: snprintf(title, sizeof(title), "NexusOS %s is ready", core.version); snprintf(text, sizeof(text), "It is downloaded and its signature is checked. This computer runs %s; it restarts once for the update.", now); button = "Install and restart"; break;
    case UPDATE_INSTALLED: glyph = G_CLOCK; tint = 0xFF9F0A; snprintf(title, sizeof(title), "NexusOS %s is installed", core.version); snprintf(text, sizeof(text), "It starts with the next restart. If it does not start, %s comes back by itself.", now); button = "Restart"; break;
    case UPDATE_ROLLED_BACK: glyph = G_RESTORE; tint = 0xFF9F0A; snprintf(title, sizeof(title), "NexusOS %s did not start", core.version); snprintf(text, sizeof(text), "This computer went back to %s. Nothing of yours was changed. It is not downloaded again unless you want to try once more.", now); button = "Download again"; break;
    case UPDATE_UNSUPPORTED: glyph = G_INFO; tint = 0x64697A; snprintf(text, sizeof(text), "%s%s.", core.reason[0] >= 'a' && core.reason[0] <= 'z' ? (char[]){(char)(core.reason[0] - 32), 0} : "", core.reason + (core.reason[0] >= 'a' && core.reason[0] <= 'z')); break;
    }
    int bw = button ? ui_button_w(button, 0) : 0, tw = w - 78 - 18 - (bw ? bw + 16 : 0), percent = mine ? progress : core.activity == UPDATE_DOWNLOADING ? core.percent : 0;
    static int height; ui_card(x, y, w, height); int top = y; y += 18;   /* the height of the last frame; the first one is not seen */
    ui_grad(x + 18, y, 44, 44, 12, ui_shade(tint, 8), ui_shade(tint, -24)); ui_glyph(glyph, x + 29, y + 11, 22, 0xFFFFFF); if (button) { ui_button(UI_ID(CORE, 0), x + w - 18 - bw, y + 5, bw, 34, button, 0, (core.status == UPDATE_ROLLED_BACK ? 0 : UI_PRIMARY) | (busy || job_pid > 0 ? UI_OFF : 0)); set_mark(M_CORE, x + w - 18 - bw / 2, y + 22); }
    ui_txt_fit(tx, y + 10, tw, title, 16, 1, UI_TEXT); y = ui_para(tx, y + 24, tw, text, 13, 18, UI_SUB, 5);
    if (busy) {
        const char* what = mine ? message : core.activity == UPDATE_CHECKING ? "Asking the update server..." : core.activity == UPDATE_INSTALLING ? "Installing..." : "Downloading in the background..."; char p[16]; snprintf(p, sizeof(p), "%d %%", percent);
        y += 16; ui_txt_fit(tx, y, w - 78 - 80, what, 13, 0, UI_TEXT); if (mine || core.activity == UPDATE_DOWNLOADING) { ui_txt_r(x + w - 18, y, p, 13, 1, UI_SUB); ui_progress(tx, y + 13, w - 78 - 18, 5, percent * 10, ui_accent); y += 20; } y += 8;
    } else if (core.error[0] && core.status != UPDATE_UNSUPPORTED) {
        bool refused = core.error_code == 6; snprintf(text, sizeof(text), "Last attempt: %s", core.error); ui_glyph(G_WARN, tx, y + 7, 15, refused ? UI_RED : UI_ORANGE); y = ui_para(tx + 22, y + 6, w - 78 - 18 - 22, text, 13, 18, refused ? 0xFF8A80 : UI_SUB, 4);
    }
    if (core.notes[0] && core.status != UPDATE_CURRENT && core.status != UPDATE_NONE && core.status != UPDATE_UNSUPPORTED) {
        y += 12; ui_hair(tx, y, w - 78); y += 10; ui_txt(tx, y + 7, "What is new", 13, 1, UI_TEXT); y += 20;
        for (const char* s = core.notes; *s;) { int n = (int)strcspn(s, "\n"); char note[320]; snprintf(note, sizeof(note), "%.*s", n, s); ui_dot(tx + 4, y + 9, 2, UI_FAINT); y = ui_para(tx + 16, y, w - 78 - 18 - 16, note, 13, 18, 0xC9CBD2, 6) + 2; s += n; if (*s) s++; }
    }
    y += 16; if (y - top != height) { height = y - top; app_redraw(); } return y;
}
static void primary(int right, int cy, bool small) {   /* Install / Remove, or how far it is */
    bool mine = job_pid > 0 && arg_count && !strcmp(args[0], sel.name); int w = small ? 92 : 116, h = 34, x = right - w; set_mark(M_PRIMARY, x + w / 2, cy);
    if (mine) { char line[24]; snprintf(line, sizeof(line), "%d %%", progress); ui_txt_c(x + w / 2, cy - 6, line, 13, 1, UI_TEXT); ui_progress(x, cy + 6, w, 5, progress * 10, ui_accent); return; }
    ui_button(UI_ID(PRIMARY, 0), x, cy - h / 2, w, h, sel.installed ? "Remove" : "Install", 0, (sel.installed ? 0 : UI_PRIMARY) | (job_pid > 0 ? UI_OFF : 0));
}
static int draw_details(int x, int y, int w) {
    char line[200], size[32]; icon(x, y, 84, sel.name); primary(x + w, y + 42, false); int tw = w - 104 - 136; ui_txt_fit(x + 104, y + 18, tw, label_of(sel.name), 24, 1, UI_TEXT); ui_txt_fit(x + 104, y + 46, tw, sel.summary, 14, 0, UI_SUB);
    if (sel.installed) { ui_glyph(G_CHECK_CIRCLE, x + 104, y + 62, 15, UI_GREEN); ui_txt(x + 125, y + 70, "Installed", 13, 0, UI_GREEN); } else ui_txt_fit(x + 104, y + 70, tw, strcmp(label_of(sel.name), sel.name) ? sel.name : "Not installed", 13, 0, UI_FAINT);
    y += 108; struct { const char* name; char value[64]; } facts[4]; int n = 0;
    facts[n].name = "Version"; snprintf(facts[n++].value, 64, "%.60s", sel.version[0] ? sel.version : "-"); facts[n].name = sel.installed ? "On the disk" : "Download"; snprintf(facts[n++].value, 64, "%s", (sel.installed ? size_disk : size_download) ? bytes_text(size, sizeof(size), sel.installed ? size_disk : size_download) : "-");
    if (!sel.installed) { facts[n].name = "On the disk"; snprintf(facts[n++].value, 64, "%s", size_disk ? bytes_text(size, sizeof(size), size_disk) : "-"); } facts[n].name = "Group"; snprintf(facts[n++].value, 64, "%s", section[0] ? section : "-");
    ui_card(x, y, w, 64); for (int i = 0; i < n; i++) { int cw = w / n, cx = x + i * cw; if (i) ui_vhair(cx, y + 14, 36); ui_txt_fit_c(cx + cw / 2, y + 23, cw - 16, facts[i].name, 12, 0, UI_FAINT); ui_txt_fit_c(cx + cw / 2, y + 43, cw - 16, facts[i].value, 14, 1, UI_TEXT); }
    y += 88; ui_txt(x, y + 8, "About", 16, 1, UI_TEXT); y += 28;
    if (about[0]) y = ui_para(x, y, w, about, 14, 21, 0xC9CBD2, 200); else { ui_txt(x, y + 10, queries[Q_DETAILS].pid > 0 ? "Reading the description..." : "There is no description.", 14, 0, UI_SUB); y += 24; }
    if (homepage[0] || maintainer[0]) { y += 18; ui_hair(x, y, w); y += 20; if (homepage[0]) { ui_glyph(G_GLOBE, x, y - 8, 16, UI_FAINT); ui_txt_fit(x + 26, y, w - 26, homepage, 13, 0, UI_SUB); y += 26; } if (maintainer[0]) { snprintf(line, sizeof(line), "Maintained by %s", maintainer); ui_glyph(G_USER, x, y - 8, 16, UI_FAINT); ui_txt_fit(x + 26, y, w - 26, line, 13, 0, UI_SUB); y += 26; } }
    return y;
}
static int draw_cards(int x, int y, int w, int top, int bottom) {   /* the Explore grid */
    if (category < 0) {
        ui_grad(x, y, w, 118, 14, ui_shade(ui_accent, -8), 0x3A2A8C); ui_txt_fit(x + 24, y + 40, w - 170, "Find something new", 24, 1, 0xFFFFFF); char line[96];
        snprintf(line, sizeof(line), app_count == 1 ? "Free software from Debian. %d program is installed." : "Free software from Debian. %d programs are installed.", app_count); ui_txt_fit(x + 24, y + 72, w - 170, line, 14, 0, 0xDDE4FF); ui_glyph_a(G_PACKAGE, x + w - 118, y + 17, 84, 0xFFFFFF, 90); y += 118 + 24; ui_txt(x, y + 8, "Popular", 16, 1, UI_TEXT); y += 30;
    }
    int cols = w >= 660 ? 3 : w >= 420 ? 2 : 1, gap = 12, cw = (w - gap * (cols - 1)) / cols, ch = 78;
    for (int i = 0; i < item_count; i++) {
        int cx = x + i % cols * (cw + gap), cy = y + i / cols * (ch + gap), id = UI_ID(ROW, i); if (cy + ch < top || cy > bottom) continue;
        if (!i) set_mark(M_ROW, cx + cw / 2, cy + ch / 2);
        ui_card(cx, cy, cw, ch); ui_hot(id, cx, cy, cw, ch); ui_hand(UI_CURSOR_HAND); if (ui_over(id) || at == i) ui_tint(cx, cy, cw, ch, 10, 0xFFFFFF, at == i ? 26 : 14); if (at == i) ui_stroke_color(cx, cy, cw, ch, 10, ui_accent, 255);
        icon(cx + 14, cy + 15, 48, items[i].name); ui_txt_fit(cx + 76, cy + 27, cw - 88 - (items[i].installed ? 22 : 0), label_of(items[i].name), 15, 1, UI_TEXT); ui_para(cx + 76, cy + 38, cw - 86, items[i].summary, 12, 16, UI_SUB, 2); if (items[i].installed) ui_glyph(G_CHECK_CIRCLE, cx + cw - 28, cy + 18, 16, UI_GREEN); ui_note_button(cx, cy, cw, ch, label_of(items[i].name));
    }
    return y + (item_count + cols - 1) / cols * (ch + gap);
}
static int draw_rows(int x, int y, int w, int top, int bottom) {
    enum { RH = 60 }; if (item_count) ui_card(x, y, w, item_count * RH);
    for (int i = 0; i < item_count; i++) {
        struct item* it = &items[i]; int ry = y + i * RH, id = UI_ID(ROW, i); if (ry + RH < top || ry > bottom) continue;
        if (!i) set_mark(M_ROW, x + w / 2, ry + RH / 2);
        ui_hot(id, x, ry, w, RH); ui_hand(UI_CURSOR_HAND); if (ui_over(id) || at == i) ui_tint(x + 4, ry + 3, w - 8, RH - 6, 8, at == i ? ui_accent : 0xFFFFFF, at == i ? 90 : 12); if (i) ui_hair(x + 66, ry, w - 66);
        icon(x + 14, ry + 11, 38, it->name); const char* name = label_of(it->name); int right = x + w - 40; char line[160]; ui_glyph(G_RIGHT, x + w - 30, ry + 22, 16, UI_FAINT);
        if (tab == UPDATES) { snprintf(line, sizeof(line), "%.40s", it->version); int tw = ui_txt_w(line, 13, 0); ui_txt_r(right, ry + 21, line, 13, 0, UI_TEXT); snprintf(line, sizeof(line), "from %.40s", it->old); int ow = ui_txt_w(line, 12, 0); ui_txt_r(right, ry + 40, line, 12, 0, UI_FAINT); right -= (tw > ow ? tw : ow) + 14; }
        else if (it->installed && tab == EXPLORE) { ui_txt_r(right, ry + 30, "Installed", 13, 0, UI_GREEN); right -= 74; } else if (tab == INSTALLED) { int vw = ui_txt_w(it->version, 12, 0); if (vw < w / 3) { ui_txt_r(right, ry + 30, it->version, 12, 0, UI_FAINT); right -= vw + 14; } }
        ui_txt_fit(x + 66, ry + 21, right - x - 66, name, 14, 1, UI_TEXT); ui_txt_fit(x + 66, ry + 40, right - x - 66, it->summary, 13, 0, UI_SUB); ui_note_button(x, ry, w, RH, name);
    }
    return y + item_count * RH;
}
static void draw_side(int h) {
    enum { SW = 214 }; ui_fill(0, 0, SW, h, UI_SIDE); ui_vhair(SW, 0, h); char badge[16]; int y = UI_HEADER + 4;
    ui_entry(UI_ID(FIND, 0), 12, y, SW - 24, 32, &search, !detail || search.text[0], "Search", G_SEARCH, 0); set_mark(M_SEARCH, SW / 2, y + 16); y += 46;
    ui_side_item(UI_ID(TAB, EXPLORE), 8, y, SW - 16, G_STAR, 0x0A84FF, "Explore", NULL, tab == EXPLORE && category < 0); y += 34; snprintf(badge, sizeof(badge), "%d", app_count);
    ui_side_item(UI_ID(TAB, INSTALLED), 8, y, SW - 16, G_CHECK_CIRCLE, 0x30A852, "Installed", app_count ? badge : NULL, tab == INSTALLED); set_mark(M_TAB1, SW / 2, y + 16); y += 34; int waiting = (update_count > 0 ? update_count : 0) + core_waits(); snprintf(badge, sizeof(badge), "%d", waiting);
    ui_side_item(UI_ID(TAB, UPDATES), 8, y, SW - 16, G_REFRESH, 0xFF7A1A, "Updates", waiting ? badge : NULL, tab == UPDATES); set_mark(M_TAB2, SW / 2, y + 16); y += 46;
    ui_side_head(20, y, "Categories"); y += 26; for (int i = 0; i < C_COUNT; i++, y += 34) ui_side_item(UI_ID(CATEGORY, i), 8, y, SW - 16, categories[i].glyph, categories[i].tint, categories[i].name, NULL, tab == EXPLORE && category == i);
}
static int strip_height(void) { return strip || job_pid > 0 ? 56 + (log_open ? 190 : 0) : 0; }
static void draw_strip(int x, int w, int h) {
    int sh = strip_height(), y = h - sh; if (!sh) return;
    ui_fill(x, y, w, sh, UI_CARD); ui_hair(x, y, w); bool busy = job_pid > 0; ui_glyph(message_bad ? G_WARN : busy ? G_DOWNLOAD : G_CHECK_CIRCLE, x + 20, y + 19, 18, message_bad ? UI_RED : busy ? ui_shade(ui_accent, 20) : UI_GREEN);
    int right = x + w - 14; if (!busy) { ui_icon_button(UI_ID(STRIP_CLOSE, 0), right - 30, y + 13, 30, G_CLOSE, 0, "Close"); right -= 38; } int bw = ui_button_w(log_open ? "Hide log" : "Show log", 0); if (log_size) { ui_button(UI_ID(STRIP_LOG, 0), right - bw, y + 13, bw, 30, log_open ? "Hide log" : "Show log", 0, UI_GHOST); right -= bw + 12; }
    if (busy) { char p[16]; snprintf(p, sizeof(p), "%d %%", progress); ui_txt_fit(x + 50, y + 20, right - x - 110, message, 13, 0, UI_TEXT); ui_txt_r(right, y + 20, p, 13, 1, UI_SUB); ui_progress(x + 50, y + 35, right - x - 50, 5, progress * 10, ui_accent); } else ui_txt_fit(x + 50, y + 28, right - x - 56, message, 14, 0, message_bad ? 0xFF8A80 : UI_TEXT);
    if (!log_open) return;
    int ly = y + 56, lh = 176; ui_box(x + 14, ly, w - 28, lh, 8, 0x141518); ui_scroll_range(&log_scroll, lh - 16, log_total); ui_clip(x + 24, ly + 8, w - 60, lh - 16); int row = 0;
    for (const char* s = log_text; *s; row++) { int n = (int)strcspn(s, "\n"), ry = ly + 8 + row * 18 - (int)log_scroll.pos; if (ry > ly - 18 && ry < ly + lh) ui_txt_n(x + 24, ry + 9, s, n > 300 ? 300 : n, 12, 0, UI_SUB); s += n; if (*s) s++; }
    ui_unclip(); if (row * 18 != log_total) { log_total = row * 18; app_redraw(); } ui_scrollbar(UI_ID(LOG_BAR, 0), x + w - 28, ly + 4, lh - 8, &log_scroll);
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int sx = 215, w = win_w - sx, h = win_h; memset(mark, 0, sizeof(mark)); draw_side(h); char line[120];
    int x = sx + 28, cw = w - 56, sh = strip_height(), view = h - UI_HEADER - sh, tx = sx + 28; if (cw > 860) { x += (cw - 860) / 2; cw = 860; }
    if (detail) { ui_icon_button(UI_ID(BACK, 0), sx + 14, 11, 30, G_LEFT, 0, "Back"); tx = sx + 54; }
    const char* title = detail ? label_of(sel.name) : tab == INSTALLED ? "Installed" : tab == UPDATES ? "Updates" : search.text[0] ? "Search results" : category >= 0 ? categories[category].name : "Explore"; int right = win_w - 16;
    if (tab == UPDATES && !detail) {
        int bw = ui_button_w("Update all", 0); if (update_count > 0) { ui_button(UI_ID(PRIMARY, 0), right - bw, 11, bw, 30, "Update all", 0, UI_PRIMARY | (job_pid > 0 ? UI_OFF : 0)); set_mark(M_PRIMARY, right - bw / 2, 26); right -= bw + 10; }
        bw = ui_button_w("Check for updates", G_REFRESH); ui_button(UI_ID(CHECK, 0), right - bw, 11, bw, 30, "Check for updates", G_REFRESH, job_pid > 0 ? UI_OFF : 0); set_mark(M_CHECK, right - bw / 2, 26); right -= bw + 10;
    } else if (tab == INSTALLED && !detail && !search.text[0]) { static const char* const scopes[] = {"Programs", "All packages"}; ui_segments(UI_ID(SCOPE, 0), right - 220, 11, 220, 30, scopes, 2, all_packages); right -= 232; }
    ui_txt_fit(tx, 26, right - tx - 10, title, 16, 1, UI_TEXT); ui_hair(sx, UI_HEADER - 1, w);
    ui_scroll_range(&scroll, view, total); ui_clip(sx, UI_HEADER, w, view); int top = UI_HEADER + 22 - (int)scroll.pos, y; int mx = sx + w / 2, my = UI_HEADER + view / 2;
    if (detail) y = draw_details(x, top, cw);
    else if (tab == EXPLORE && !catalogue && !item_count) {
        ui_empty(mx, my - 40, G_PACKAGE, "Get the list of software", "Once, then you can search more than 60,000 packages."); int bw = ui_button_w("Download the list", G_DOWNLOAD) + 12; ui_button(UI_ID(CHECK, 0), mx - bw / 2, my + 48, bw, 36, "Download the list", G_DOWNLOAD, UI_PRIMARY | (job_pid > 0 ? UI_OFF : 0)); set_mark(M_CHECK, mx, my + 66); y = top;
    } else if (tab == EXPLORE && !search.text[0]) y = draw_cards(x, top, cw, UI_HEADER, UI_HEADER + view);
    else {
        y = top; if (tab == UPDATES) { y = draw_core(x, y, cw) + 22; my = y + 96 > my ? y + 96 : my; } bool waiting = tab == EXPLORE ? search_at || queries[Q_SEARCH].pid > 0 : tab == UPDATES ? update_count < 0 : queries[Q_INSTALLED].pid > 0;
        if (item_count) { snprintf(line, sizeof(line), tab == UPDATES ? (item_count == 1 ? "%d update is ready" : "%d updates are ready") : item_count == 1 ? "%d package" : item_count >= 400 && tab == EXPLORE ? "The best %d matches" : "%d packages", item_count); if (tab == INSTALLED && !all_packages && !search.text[0]) snprintf(line, sizeof(line), item_count == 1 ? "%d program" : "%d programs", item_count); ui_txt(x + 2, y + 6, line, 13, 0, UI_SUB); y = draw_rows(x, y + 24, cw, UI_HEADER, UI_HEADER + view); }
        else if (waiting) ui_empty(mx, my, tab == UPDATES ? G_REFRESH : G_SEARCH, tab == UPDATES ? "Looking for updates" : tab == EXPLORE ? "Searching" : "Reading the list", "One moment.");
        else if (tab == UPDATES) { ui_empty(mx, my, catalogue ? G_CHECK_CIRCLE : G_REFRESH, catalogue ? (core_waits() ? "All programs are up to date" : "Everything is up to date") : "No list of software yet", catalogue ? "Check for updates asks the servers again." : "Check for updates downloads it."); y = my + 60; }
        else ui_empty(mx, my, G_SEARCH, "Nothing found", tab == INSTALLED ? "No installed package has this name." : "Try another word, or fewer letters.");
    }
    ui_unclip(); if (y - top + 44 != total) { total = y - top + 44; app_redraw(); } ui_scrollbar(UI_ID(BAR, 0), win_w - 11, UI_HEADER, view, &scroll); draw_strip(sx + 1, w - 1, h);
}

/* ---- input ---- */
static void go_back(void) { detail = false; scroll.pos = scroll.target = 0; drop_query(Q_DETAILS); app_redraw(); }
static void act(void) { if (detail) request(sel.installed ? "remove" : "install", sel.name); else if (tab == UPDATES && update_count > 0) request("upgrade", NULL); }
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit);
    switch (UI_KIND(hit)) {
    case TAB: show_tab((enum tab)i, C_ALL); break; case CATEGORY: show_tab(EXPLORE, i); break; case FIND: ui_edit_click(&search, hit, x); break;
    case ROW: if (i < item_count) open_details(&items[i]); break; case BACK: go_back(); break; case PRIMARY: act(); break; case CHECK: request("update", NULL); break; case CORE: core_act(); break;
    case SCOPE: all_packages = i; scroll.pos = scroll.target = 0; list_installed(); break; case STRIP_LOG: log_open = !log_open; log_scroll.pos = log_scroll.target = 1e9; break; case STRIP_CLOSE: strip = log_open = false; break;
    }
    app_redraw();
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (sym == XKB_KEY_Escape) { if (detail) go_back(); else if (search.text[0]) { ui_edit_set(&search, ""); search_changed(true); } return true; }
    if ((mods & APP_ALT) && sym == XKB_KEY_Left) { if (detail) go_back(); return true; }
    if ((mods & APP_CTRL) && (sym == XKB_KEY_f || sym == XKB_KEY_F)) { if (detail) go_back(); ui_edit_all(&search); return true; }
    if ((mods & APP_CTRL) && sym >= XKB_KEY_1 && sym <= XKB_KEY_3) { show_tab((enum tab)(sym - XKB_KEY_1), C_ALL); return true; }
    if (sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down) { ui_scroll_by(&scroll, (sym == XKB_KEY_Page_Down ? 1 : -1) * scroll.view * 9 / 10); return true; }
    if (detail && (sym == XKB_KEY_Up || sym == XKB_KEY_Down)) { ui_scroll_by(&scroll, sym == XKB_KEY_Down ? 60 : -60); return true; }
    if (sym == XKB_KEY_Up || sym == XKB_KEY_Down) { if (item_count) { at += sym == XKB_KEY_Down ? 1 : -1; if (at < 0) at = 0; if (at >= item_count) at = item_count - 1; if (tab != EXPLORE || search.text[0]) ui_scroll_show(&scroll, 46 + at * 60, 46 + at * 60 + 84); } app_redraw(); return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (detail) act(); else if (at >= 0 && at < item_count) open_details(&items[at]); else if (tab == EXPLORE && search.text[0]) search_changed(true); return true; }
    char before[1024]; memcpy(before, search.text, sizeof(before)); if (!ui_edit_key(&search, sym, mods, utf8)) return false;
    if (strcmp(before, search.text)) search_changed(false);
    app_redraw(); return true;
}
static void wheel(int x, int y, int dx, int dy) { (void)dx; ui_scroll_by(log_open && x > 215 && y > win_h - strip_height() ? &log_scroll : &scroll, dy); }
static void drag(int x, int y, int phase) {
    static int held; if (!phase) held = UI_KIND(ui_at(x, y)); if (held == BAR) ui_scroll_drag(&scroll, y, UI_HEADER, win_h - UI_HEADER - strip_height(), phase); else if (held == LOG_BAR) ui_scroll_drag(&log_scroll, y, win_h - 186, 168, phase);
}
static bool tick(void) {
    static char last[400]; char line[400]; bool changed = query_events(); if (job_events()) changed = true;
    if ((!core_at || (tab == UPDATES && app_ms() - core_at >= 1000)) && core_look()) changed = true;
    if (search_at && app_ms() >= search_at && !ask_search()) { item_count = 0; changed = true; }
    if (strip && !message_bad && !log_open && job_pid <= 0 && app_ms() - told_at > 8000) { strip = false; changed = true; }   /* good news leaves by itself */
    int ax = 0, ay = 0; if (!ui_ask_centre(&ax, &ay)) ax = ay = 0;
    snprintf(line, sizeof(line), "UI tab=%d items=%d selected=%s asking=%d primary=%d,%d search=%d,%d row0=%d,%d tab1=%d,%d tab2=%d,%d check=%d,%d auth=%d,%d core=%d,%d", tab, item_count, detail ? sel.name : "-", ui_asking(), mark[M_PRIMARY][0], mark[M_PRIMARY][1],
        mark[M_SEARCH][0], mark[M_SEARCH][1], mark[M_ROW][0], mark[M_ROW][1], mark[M_TAB1][0], mark[M_TAB1][1], mark[M_TAB2][0], mark[M_TAB2][1], mark[M_CHECK][0], mark[M_CHECK][1], ax, ay, mark[M_CORE][0], mark[M_CORE][1]);
    if (strcmp(line, last) && win_w) { snprintf(last, sizeof(last), "%s", line); say("%s", line); }
    return changed;
}
static void cleanup(void) {   /* a change that runs is not cut off: apt and dpkg write to pipes that somebody must read */
    for (int k = 0; k < Q_COUNT; k++) if (k != Q_INSTALLED || queries[k].pid > 0) drop_query((enum query)k);
    while (job_pid > 0) { job_events(); if (job_pid > 0) usleep(50000); }
    for (int k = 0; k < Q_COUNT; k++) drop_query((enum query)k);
    say("CLOSED");
}
int software_app_open(const char* argument) {
    signal(SIGPIPE, SIG_IGN); for (int k = 0; k < Q_COUNT; k++) queries[k].fd = -1;
    if (argument && !strcmp(argument, "--updates")) tab = UPDATES; else if (argument && argument[0] && argument[0] != '-') { ui_edit_set(&search, argument); search_at = app_ms(); }   /* a package another application needs */
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 80, .cleanup = cleanup};
    int id = window_create("Software", 0, 0, 80, 40, draw, NULL); if (id < 0) return id;
    app_size(1000, 680, 640, 440); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click);
    say("STARTED"); ask_installed(); ask_featured(); ask_updates(); return id;
}
