/* Settings > Wi-Fi (also in `aurora-app network`) and `aurora-app network --wifi ...`.
 *
 * Wi-Fi is wpa_supplicant (Debian's, arch/x86_64/wifi_install.py) over the kernel's nl80211; this file only talks to
 * its control socket (the protocol wpa_cli speaks): STATUS, SCAN, SCAN_RESULTS, LIST_NETWORKS, ADD/SET/SELECT/
 * REMOVE_NETWORK, SAVE_CONFIG. A system wpa_supplicant (control directory /run/wpa_supplicant) is used when one runs;
 * otherwise the session starts its own for the first wl* interface with the saved networks of
 * /home/nexus/.aurora/wpa_supplicant-IFACE.conf (mode 0600: it holds the passphrases; update_config=1 so "Connect"
 * and "Forget" persist), control directory /tmp/aurora-wpa. `aurora-app network --apply` (the boot step) starts it when
 * saved networks exist, so they reconnect at boot.
 * Security: WPA2-PSK ("psk"), WPA3-SAE ("sae_password" via psk, ieee80211w=2), WPA2/WPA3 transition, open networks.
 * CLI (also what tests/test_x64_wifi.py drives): status | scan | saved | connect SSID [PASSPHRASE] | forget SSID.
 * The privileged part (wpa_supplicant and the nl80211 configuration it does) is root's: with nexus-netd running (the
 * desktop) its system supplicant is used through netd (via_netd below); the session-owned supplicant remains for a
 * root test agent without netd (tests/test_x64_wifi.py). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_host.h"
#include "aurora_settings.h"
#include "aurora_ui.h"
#include "privileged.h"

#define OWN_DIR "/tmp/aurora-wpa"
#define SYSTEM_DIR "/run/wpa_supplicant"
#define CONF_FMT "/home/nexus/.aurora/wpa_supplicant-%s.conf"
#define MAX_NETS 32

struct wifi_net { char ssid[33], bssid[18], security[16]; int signal, freq; bool saved, current; };
static struct wifi_net nets[MAX_NETS]; static int net_count, selected = -1;
static char iface[IFNAMSIZ], state[32], current_ssid[33], current_bssid[18], current_security[24], wifi_message[160]; static struct ui_edit password;
static int current_signal; static bool password_focus;
static unsigned serial;

/* With the root network service (nexus-netd, netcfg.h; linked into aurora-app through aurora_network.c) the system
 * wpa_supplicant is netd's: status/scan go through its read-only WPA proxy, connect/forget are authorized changes
 * (org.nexus.network.configure: the Aurora authentication dialog on AUTH-REQUIRED). Weak: the headless test CLI
 * (tests/wifi/aurora_wifi_cli.c) links without it and keeps the session-owned supplicant below. */
bool netd_request(const char* request, char* reply, size_t size, bool interactive, const char* app) __attribute__((weak));
static int netd_mode = -1;
static bool via_netd(void) {
    if (netd_mode < 0) { char r[64]; netd_mode = netd_request && netd_request("PING\n", r, sizeof(r), false, NULL) && !strncmp(r, "OK", 2); }
    return netd_mode == 1;
}
static void hex_of(const char* text, char* out, size_t size) {
    size_t n = 0; for (; *text && n + 3 < size; text++) n += (size_t)snprintf(out + n, size - n, "%02x", (unsigned char)*text);
    out[n] = 0;
}
static bool find_iface(void) {
    struct if_nameindex* list = if_nameindex(); iface[0] = 0;
    for (struct if_nameindex* i = list; list && i->if_index; i++) if (!strncmp(i->if_name, "wl", 2)) { snprintf(iface, sizeof(iface), "%s", i->if_name); break; }
    if (list) if_freenameindex(list);
    return iface[0] != 0;
}
static void ctrl_path(char* out, size_t size, const char* dir) { snprintf(out, size, "%s/%s", dir, iface); }
/* Only a control directory that root or we own and nobody else can write: the passphrases go through it */
static bool dir_trusted(const char* dir) {
    struct stat st; if (lstat(dir, &st) || !S_ISDIR(st.st_mode)) return false;
    return (st.st_uid == getuid() || st.st_uid == 0) && !(st.st_mode & 022);
}
static bool ctrl_exists(const char* dir) { char p[108]; ctrl_path(p, sizeof(p), dir); struct stat st; return dir_trusted(dir) && !stat(p, &st) && S_ISSOCK(st.st_mode); }
/* One request on wpa_supplicant's control socket; false when it does not answer. Unsolicited "<N>" events are skipped. */
static bool wpa(const char* command, char* reply, size_t size) {
    reply[0] = 0;
    if (via_netd()) {   /* read-only commands and SCAN through nexus-netd */
        char request[160]; snprintf(request, sizeof(request), "WPA %s %s\n", iface, command);
        return netd_request(request, reply, size, false, NULL) && strncmp(reply, "FAIL not-allowed", 16) && strncmp(reply, "FAIL no-supplicant", 18);
    }
    const char* dir = ctrl_exists(SYSTEM_DIR) ? SYSTEM_DIR : OWN_DIR;
    if (!dir_trusted(dir)) return false;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0); if (fd < 0) return false;
    struct sockaddr_un local = {.sun_family = AF_UNIX}, peer = {.sun_family = AF_UNIX};
    snprintf(local.sun_path, sizeof(local.sun_path), "/tmp/aurora-wpa-client-%d-%u", (int)getpid(), serial++);
    unlink(local.sun_path);
    ctrl_path(peer.sun_path, sizeof(peer.sun_path), dir);
    bool ok = !bind(fd, (struct sockaddr*)&local, sizeof(local)) && !connect(fd, (struct sockaddr*)&peer, sizeof(peer)) &&
              send(fd, command, strlen(command), 0) == (ssize_t)strlen(command);
    while (ok) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 4000) <= 0) { ok = false; break; }
        ssize_t n = recv(fd, reply, size - 1, 0); if (n < 0) { ok = false; break; }
        reply[n] = 0; if (reply[0] != '<') break;
    }
    close(fd); unlink(local.sun_path);
    return ok;
}
static bool wpa_ok(const char* command) { char r[64]; return wpa(command, r, sizeof(r)) && !strncmp(r, "OK", 2); }
static void conf_path(char* out, size_t size) { snprintf(out, size, CONF_FMT, iface); }
static bool conf_has_networks(void) {
    char path[128]; conf_path(path, sizeof(path)); FILE* f = fopen(path, "re"); if (!f) return false;
    char l[256]; bool any = false; while (fgets(l, sizeof(l), f)) if (!strncmp(l, "network={", 9)) any = true;
    fclose(f); return any;
}
/* A wpa_supplicant for the interface: the system's, or ours (started here). ask: the user wants it now, so nexus-netd's
 * question for the password may come up; false (the page only opened, the boot step): no question. */
static bool start_supplicant(bool ask) {
    if (!iface[0] && !find_iface()) { snprintf(wifi_message, sizeof(wifi_message), "No Wi-Fi adapter"); return false; }
    char r[256]; if (wpa("PING", r, sizeof(r)) && !strncmp(r, "PONG", 4)) return true;
    if (via_netd()) {   /* nexus-netd runs the system supplicant */
        char request[64]; snprintf(request, sizeof(request), "WIFI-START %s\n", iface);
        if (netd_request(request, r, sizeof(r), ask, "Network") && !strncmp(r, "OK", 2)) return true;
        r[strcspn(r, "\n")] = 0;
        if (!strcmp(r, "AUTH-REQUIRED")) snprintf(wifi_message, sizeof(wifi_message), "Wi-Fi is off. Press Search to turn it on.");
        else snprintf(wifi_message, sizeof(wifi_message), "Wi-Fi service: %s", r[0] ? r : "no answer");
        return false;
    }
    if (access("/usr/sbin/wpa_supplicant", X_OK)) { snprintf(wifi_message, sizeof(wifi_message), "wpa_supplicant is not installed (wifi_install.py)"); return false; }
    char path[128]; conf_path(path, sizeof(path));
    mkdir("/home", 0755); mkdir("/home/nexus", 0755); mkdir("/home/nexus/.aurora", 0700); mkdir(OWN_DIR, 0700);   /* (exist on a desktop) */
    if (!dir_trusted(OWN_DIR)) { snprintf(wifi_message, sizeof(wifi_message), "%s is not private; not using it", OWN_DIR); return false; }
    if (access(path, F_OK)) {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0) { const char* head = "ctrl_interface=" OWN_DIR "\nupdate_config=1\nsae_pwe=2\n"; ssize_t w = write(fd, head, strlen(head)); (void)w; close(fd); }
    }
    pid_t child = fork();
    if (!child) {
        char* args[] = {"/usr/sbin/wpa_supplicant", "-B", "-q", "-i", iface, "-D", "nl80211", "-c", path, NULL};
        char* env[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL};
        umask(077);                                  /* SAVE_CONFIG rewrites the file: keep it private */
        execve(args[0], args, env); _exit(127);
    }
    if (child < 0) return false;
    int status = child_status(child);
    for (int i = 0; i < 40; i++) { if (wpa("PING", r, sizeof(r)) && !strncmp(r, "PONG", 4)) return true; usleep(100000); }
    snprintf(wifi_message, sizeof(wifi_message), "wpa_supplicant did not start (status %d)", status);
    return false;
}
static bool ensure_supplicant(void) { return start_supplicant(true); }
static void security_of(const char* flags, char* out, size_t size) {
    bool sae = strstr(flags, "SAE") != NULL, psk = strstr(flags, "PSK") != NULL, eap = strstr(flags, "EAP") != NULL;
    snprintf(out, size, "%s", sae && psk ? "WPA2/WPA3" : sae ? "WPA3" : psk ? "WPA2" : eap ? "Enterprise" : strstr(flags, "WEP") ? "WEP" : "Open");
}
/* What the running connection uses: "key_mgmt=" of wpa_supplicant's STATUS. The scan (security_of) says what a network
 * offers, and the one with this name that was scanned need not be the access point joined. */
static void security_used(const char* mgmt, char* out, size_t size) {
    bool eap = strstr(mgmt, "EAP") || strstr(mgmt, "802.1X");
    snprintf(out, size, "%s", eap ? "Enterprise" : strstr(mgmt, "SAE") ? "WPA3" : strstr(mgmt, "WPA2-PSK") || strstr(mgmt, "FT-PSK") ? "WPA2" :
             strstr(mgmt, "WPA-PSK") ? "WPA" : !strcmp(mgmt, "NONE") ? "Open" : mgmt);
}
static int level_of(int signal) { return signal >= -55 ? 4 : signal >= -65 ? 3 : signal >= -75 ? 2 : 1; }
static int by_use(const void* a, const void* b) {   /* in use, saved, near; then by name, so that the list stays put */
    const struct wifi_net *x = a, *y = b; if (x->current != y->current) return x->current ? -1 : 1;
    if (x->saved != y->saved) return x->saved ? -1 : 1;
    int d = level_of(y->signal) - level_of(x->signal); return d ? d : strcasecmp(x->ssid, y->ssid);
}
static void aurora_wifi_refresh(void) {
    /* Keep selection tied to the same SSID and security mode across scans.
     * A network moving into the old row must not receive the password. */
    struct wifi_net previous = {0};
    if (selected >= 0 && selected < net_count) previous = nets[selected];
    selected = -1;
    net_count = 0; state[0] = current_ssid[0] = current_bssid[0] = current_security[0] = 0; current_signal = 0;
    if (!find_iface()) {
        explicit_bzero(&password, sizeof(password)); password_focus = false;
        snprintf(wifi_message, sizeof(wifi_message), "No Wi-Fi adapter");
        return;
    }
    static char r[8192];
    if (!wpa("STATUS", r, sizeof(r))) {
        explicit_bzero(&password, sizeof(password)); password_focus = false;
        snprintf(state, sizeof(state), "not running"); return;
    }
    for (char* l = strtok(r, "\n"); l; l = strtok(NULL, "\n")) {
        if (!strncmp(l, "wpa_state=", 10)) snprintf(state, sizeof(state), "%s", l + 10);
        else if (!strncmp(l, "ssid=", 5)) snprintf(current_ssid, sizeof(current_ssid), "%s", l + 5);
        else if (!strncmp(l, "bssid=", 6)) snprintf(current_bssid, sizeof(current_bssid), "%s", l + 6);
        else if (!strncmp(l, "key_mgmt=", 9)) security_used(l + 9, current_security, sizeof(current_security));
    }
    if (wpa("SIGNAL_POLL", r, sizeof(r))) { char* s = strstr(r, "RSSI="); if (s) current_signal = atoi(s + 5); }
    static char saved[4096]; if (!wpa("LIST_NETWORKS", saved, sizeof(saved))) saved[0] = 0;
    if (wpa("SCAN_RESULTS", r, sizeof(r))) {
        char* save = NULL;
        for (char* l = strtok_r(r, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
            char bssid[18], flags[200], ssid[64] = ""; int freq, signal;
            if (sscanf(l, "%17s %d %d %199s %63[^\n]", bssid, &freq, &signal, flags, ssid) < 4 || !strcmp(bssid, "bssid")) continue;
            if (!ssid[0]) continue;                                                         /* hidden */
            int k = -1; for (int i = 0; i < net_count; i++) if (!strcmp(nets[i].ssid, ssid)) k = i;
            if (k >= 0 && (!strcmp(nets[k].bssid, current_bssid) || (nets[k].signal >= signal && strcmp(bssid, current_bssid)))) continue;   /* one row per SSID: the BSS in use (its security is what counts), else the strongest one */
            if (k < 0) { if (net_count >= MAX_NETS) continue; k = net_count++; }
            struct wifi_net* n = &nets[k]; memset(n, 0, sizeof(*n));
            snprintf(n->ssid, sizeof(n->ssid), "%s", ssid); snprintf(n->bssid, sizeof(n->bssid), "%s", bssid);
            n->signal = signal; n->freq = freq; security_of(flags, n->security, sizeof(n->security));
        }
    }
    for (int i = 0; i < net_count; i++) {
        char needle[40]; snprintf(needle, sizeof(needle), "\t%s\t", nets[i].ssid);
        nets[i].saved = strstr(saved, needle) != NULL;
        nets[i].current = !strcmp(state, "COMPLETED") && !strcmp(nets[i].ssid, current_ssid);
    }
    if (net_count > 1) qsort(nets, (size_t)net_count, sizeof(nets[0]), by_use);
    for (int i = 0; i < net_count; i++) {
        if (!strcmp(previous.ssid, nets[i].ssid) && !strcmp(previous.security, nets[i].security)) selected = i;
    }
    if (selected < 0) { explicit_bzero(&password, sizeof(password)); password_focus = false; }
}
static int saved_id(const char* ssid) {
    static char r[4096]; if (!wpa("LIST_NETWORKS", r, sizeof(r))) return -1;
    for (char* l = strtok(r, "\n"); l; l = strtok(NULL, "\n")) { int id; char s[64]; if (sscanf(l, "%d\t%63[^\t]", &id, s) == 2 && !strcmp(s, ssid)) return id; }
    return -1;
}
static bool quoted_ok(const char* s) { for (; *s; s++) if (*s == '"' || *s == '\n' || *s == '\\') return false; return true; }
/* Save (or update) a network and connect to it */
static bool wifi_connect(const char* ssid, const char* secret, const char* security) {
    if (!ensure_supplicant()) return false;
    size_t sl = strlen(ssid), pl = secret ? strlen(secret) : 0;
    if (!sl || sl > 32 || !quoted_ok(ssid) || (secret && !quoted_ok(secret))) { snprintf(wifi_message, sizeof(wifi_message), "Invalid network name or password"); return false; }
    bool open = security && !strcmp(security, "Open");
    if (!open && (pl < 8 || pl > 63)) { snprintf(wifi_message, sizeof(wifi_message), "The password must have 8 to 63 characters"); return false; }
    if (via_netd()) {   /* an authorized change through nexus-netd */
        char request[400], ssid_hex[80], secret_hex[140] = "", r[200];
        hex_of(ssid, ssid_hex, sizeof(ssid_hex)); if (!open) hex_of(secret, secret_hex, sizeof(secret_hex));
        snprintf(request, sizeof(request), "WIFI-CONNECT %s %s %s %s\n", iface, ssid_hex, open ? "Open" : security ? security : "WPA2/WPA3", secret_hex);
        bool sent = netd_request(request, r, sizeof(r), true, "Network");
        memset(request, 0, sizeof(request)); memset(secret_hex, 0, sizeof(secret_hex)); r[strcspn(r, "\n")] = 0;
        bool ok = sent && !strncmp(r, "OK", 2);
        snprintf(wifi_message, sizeof(wifi_message), ok ? "Connecting to %s..." : "Could not configure %s: %s", ssid, sent ? r : "no service");
        return ok;
    }
    int id = saved_id(ssid); char r[64], c[200];
    if (id < 0) { if (!wpa("ADD_NETWORK", r, sizeof(r)) || (id = atoi(r)) < 0 || r[0] < '0' || r[0] > '9') { snprintf(wifi_message, sizeof(wifi_message), "wpa_supplicant refused a new network"); return false; } }
    bool ok = true;
    snprintf(c, sizeof(c), "SET_NETWORK %d ssid \"%s\"", id, ssid); ok &= wpa_ok(c);
    const char* mgmt = open ? "NONE" : security && !strcmp(security, "WPA3") ? "SAE" : security && !strcmp(security, "WPA2") ? "WPA-PSK" : "WPA-PSK SAE";
    snprintf(c, sizeof(c), "SET_NETWORK %d key_mgmt %s", id, mgmt); ok &= wpa_ok(c);
    if (!open) {
        snprintf(c, sizeof(c), "SET_NETWORK %d psk \"%s\"", id, secret); ok &= wpa_ok(c);
        snprintf(c, sizeof(c), "SET_NETWORK %d ieee80211w %d", id, !strcmp(mgmt, "SAE") ? 2 : !strcmp(mgmt, "WPA-PSK SAE") ? 1 : 0); ok &= wpa_ok(c);
    }
    snprintf(c, sizeof(c), "SELECT_NETWORK %d", id); ok &= wpa_ok(c);
    wpa_ok("ENABLE_NETWORK all no-connect");     /* SELECT disables the others: keep them saved for auto-join */
    ok &= wpa_ok("SAVE_CONFIG");
    snprintf(wifi_message, sizeof(wifi_message), ok ? "Connecting to %s..." : "Could not configure %s", ssid);
    return ok;
}
static bool wifi_forget(const char* ssid) {
    if (!ensure_supplicant()) return false;
    if (via_netd()) {
        char request[160], ssid_hex[80], r[200]; hex_of(ssid, ssid_hex, sizeof(ssid_hex));
        snprintf(request, sizeof(request), "WIFI-FORGET %s %s\n", iface, ssid_hex);
        bool sent = netd_request(request, r, sizeof(r), true, "Network"); r[strcspn(r, "\n")] = 0;
        bool ok = sent && !strncmp(r, "OK", 2);
        snprintf(wifi_message, sizeof(wifi_message), ok ? "Forgot %s" : "Could not forget %s: %s", ssid, sent ? r : "no service");
        return ok;
    }
    int id = saved_id(ssid); if (id < 0) { snprintf(wifi_message, sizeof(wifi_message), "%s is not saved", ssid); return false; }
    char c[64]; snprintf(c, sizeof(c), "REMOVE_NETWORK %d", id);
    bool ok = wpa_ok(c) && wpa_ok("SAVE_CONFIG");
    snprintf(wifi_message, sizeof(wifi_message), ok ? "Forgot %s" : "Could not forget %s", ssid);
    return ok;
}
/* Boot step (aurora-app network --apply): reconnect to saved networks */
void aurora_wifi_boot(void) { if (find_iface() && conf_has_networks()) start_supplicant(false); }

/* ---- CLI ---- */
int aurora_wifi_cli(int argc, char** argv) {
    const char* cmd = argc ? argv[0] : "status";
    if (!find_iface()) { puts("wifi: no Wi-Fi adapter"); return 1; }
    if (!strcmp(cmd, "status")) {
        aurora_wifi_refresh();
        printf("wifi iface=%s state=%s ssid=%s bssid=%s signal=%d\n", iface, state[0] ? state : "-", current_ssid, current_bssid, current_signal);
        return 0;
    }
    if (!strcmp(cmd, "scan")) {
        if (!ensure_supplicant()) { printf("wifi: %s\n", wifi_message); return 1; }
        wpa_ok("SCAN"); sleep(3); aurora_wifi_refresh();
        for (int i = 0; i < net_count; i++) printf("%s\t%d dBm\t%s\t%s%s\n", nets[i].ssid, nets[i].signal, nets[i].security, nets[i].saved ? "saved" : "-", nets[i].current ? " connected" : "");
        return 0;
    }
    if (!strcmp(cmd, "saved")) {
        if (!ensure_supplicant()) { printf("wifi: %s\n", wifi_message); return 1; }
        static char r[4096]; if (!wpa("LIST_NETWORKS", r, sizeof(r))) return 1;
        for (char* l = strtok(r, "\n"); l; l = strtok(NULL, "\n")) { int id; char s[64]; if (sscanf(l, "%d\t%63[^\t]", &id, s) == 2) printf("saved %s\n", s); }
        return 0;
    }
    if (!strcmp(cmd, "connect") && argc >= 2) {
        if (!ensure_supplicant()) { printf("wifi: %s\n", wifi_message); return 1; }
        wpa_ok("SCAN"); sleep(2); aurora_wifi_refresh();
        /* A copy: every refresh sorts the list again. With a password never an open network: anybody nearby can use its name. */
        char security[sizeof(nets[0].security)]; snprintf(security, sizeof(security), "%s", argc >= 3 ? "WPA2/WPA3" : "Open");
        for (int i = 0; i < net_count; i++) if (!strcmp(nets[i].ssid, argv[1]) && (argc < 3 || strcmp(nets[i].security, "Open"))) memcpy(security, nets[i].security, sizeof(security));
        if (!wifi_connect(argv[1], argc >= 3 ? argv[2] : NULL, security)) { printf("wifi: %s\n", wifi_message); return 1; }
        for (int i = 0; i < 40; i++) { aurora_wifi_refresh(); if (!strcmp(state, "COMPLETED") && !strcmp(current_ssid, argv[1])) break; usleep(500000); }
        bool joined = !strcmp(state, "COMPLETED") && !strcmp(current_ssid, argv[1]);   /* THIS network, not a saved fallback */
        printf("wifi connect %s security=%s state=%s bssid=%s signal=%d\n", argv[1], joined && current_security[0] ? current_security : security, state, current_bssid, current_signal);
        return joined ? 0 : 1;
    }
    if (!strcmp(cmd, "forget") && argc >= 2) { bool ok = wifi_forget(argv[1]); printf("wifi: %s\n", wifi_message); return ok ? 0 : 1; }
    fputs("usage: aurora-app network --wifi status|scan|saved|connect SSID [PASSPHRASE]|forget SSID\n", stderr);
    return 2;
}

/* ---- the page ---- */
enum { NET = 1, SECRET, REVEAL, CONNECT, FORGET, SCAN };
static uint64_t refreshed_ms, scanned_ms; static bool reveal;
bool settings_wifi_present(void) { return find_iface(); }
static void tell(void) { if (wifi_message[0]) settings_message(wifi_message); }
static void scan(bool ask) { wifi_message[0] = 0; if (start_supplicant(ask)) { wpa_ok("SCAN"); scanned_ms = app_ms(); } else tell(); }
static void enter(void) { password_focus = false; selected = -1; explicit_bzero(&password, sizeof(password)); aurora_wifi_refresh(); refreshed_ms = app_ms(); if (iface[0]) scan(false); }
static void leave(void) { explicit_bzero(&password, sizeof(password)); password_focus = false; }
static void bars(int x, int cy, int signal, uint32_t color) { int level = level_of(signal); for (int i = 0; i < 4; i++) { int h = 4 + i * 4; ui_box(x + i * 5, cy + 8 - h, 3, h, 1, i < level ? color : ui_mix_colors(UI_CARD, 0xFFFFFF, 40)); } }
static int draw(int x, int y, int w) {
    static char shown[200]; char now[200]; snprintf(now, sizeof(now), "iface=%s state=%s ssid=%s networks=%d", iface[0] ? iface : "-", state[0] ? state : "-", !strcmp(state, "COMPLETED") ? current_ssid : "-", net_count);
    if (strcmp(now, shown)) { memcpy(shown, now, sizeof(shown)); printf("[64] AURORA WIFI PAGE %s\n", now); fflush(stdout); }   /* for the tests: what the page shows */
    if (!iface[0]) { ui_empty(x + w / 2, y + 150, G_WIFI, "No Wi-Fi adapter", "Connect a USB Wi-Fi adapter. A cable works too: see Network."); return y + 260; }
    bool online = !strcmp(state, "COMPLETED"), joining = !strcmp(state, "ASSOCIATING") || !strcmp(state, "AUTHENTICATING") || !strcmp(state, "4WAY_HANDSHAKE") || !strcmp(state, "GROUP_HANDSHAKE") || !strcmp(state, "ASSOCIATED"), searching = app_ms() - scanned_ms < 4000 && scanned_ms; char text[120];
    ui_card(x, y, w, 76); set_badge(x + 16, y + 18, 40, G_WIFI, online ? 0x34C759 : 0x0A84FF); ui_txt_fit(x + 70, y + 28, w - 190, online ? current_ssid : joining ? "Connecting..." : "Not connected", 15, 1, UI_TEXT);
    if (online) snprintf(text, sizeof(text), "Connected, %s signal", current_signal >= -55 ? "very good" : current_signal >= -67 ? "good" : current_signal >= -75 ? "weak" : "very weak"); else snprintf(text, sizeof(text), "%s", searching ? "Looking for networks" : "Choose a network below");
    ui_txt_fit(x + 70, y + 49, w - 190, text, 12, 0, UI_SUB); int bw = ui_button_w("Search", G_REFRESH); ui_button(UI_ID(SCAN, 0), x + w - 16 - bw, y + 22, bw, 32, "Search", G_REFRESH, searching ? UI_OFF : 0); y += 76;
    y = set_head(x, y + SET_GAP, w, "Networks", NULL); int open_h = 0; if (selected >= 0) { const struct wifi_net* n = &nets[selected]; open_h = n->current || (n->saved && !password_focus) || !strcmp(n->security, "Open") || !strcmp(n->security, "Enterprise") || !strcmp(n->security, "WEP") ? 52 : 56; }
    ui_card(x, y, w, net_count ? net_count * SET_ROW + open_h : 80); if (!net_count) ui_txt_c(x + w / 2, y + 40, searching ? "Looking for networks..." : "No networks nearby", 13, 0, UI_FAINT);
    for (int i = 0; i < net_count; i++) {
        const struct wifi_net* n = &nets[i]; int id = UI_ID(NET, i); bool open = !strcmp(n->security, "Open"), can = open || !strncmp(n->security, "WPA", 3);
        const char* shown = n->current && current_security[0] ? current_security : n->security;   /* connected: what is really used */
        ui_hot(id, x, y, w, SET_ROW); if (i == selected) ui_tint(x + 4, y + 4, w - 8, SET_ROW + open_h - 8, 9, 0xFFFFFF, 14); else if (ui_over(id)) ui_tint(x + 4, y + 4, w - 8, SET_ROW - 8, 9, 0xFFFFFF, 10);
        if (i && i != selected && i - 1 != selected) set_line(x + 32, y, w - 32);
        bars(x + 18, y + SET_ROW / 2, n->signal, n->current ? UI_GREEN : UI_TEXT); snprintf(text, sizeof(text), "%s%s%s", n->current ? "Connected, " : n->saved ? "Saved, " : "", !strcmp(shown, "Open") ? "without a password" : shown, n->freq >= 5925 ? ", 6 GHz" : n->freq >= 5000 ? ", 5 GHz" : ", 2.4 GHz");
        set_row(x + 34, y, w - 34, SET_ROW, n->ssid, text, 40); if (n->current) ui_glyph(G_CHECK, x + w - 36, y + 16, 18, UI_GREEN); else if (!open) ui_glyph(G_LOCK, x + w - 34, y + 17, 15, UI_FAINT); ui_note_button(x, y, w, SET_ROW, n->ssid); y += SET_ROW;
        if (i != selected) continue;
        int right = x + w - 16, cw = ui_button_w("Connect", 0), fw = ui_button_w("Forget", 0); if (!n->current && can) { ui_button(UI_ID(CONNECT, 0), right - cw, y + 4, cw, 34, "Connect", 0, UI_PRIMARY | (!open && !n->saved && strlen(password.text) < 8 ? UI_OFF : 0)); right -= cw + 8; }
        if (n->saved || n->current) { ui_button(UI_ID(FORGET, 0), right - fw, y + 4, fw, 34, "Forget", 0, 0); right -= fw + 8; }
        if (!can) ui_txt_fit(x + 50, y + 20, right - x - 50, strcmp(n->security, "WEP") ? "Company networks with a user name are not supported yet." : "WEP is not safe and is not supported.", 12, 0, UI_ORANGE);
        else if (!open && !n->current && !n->saved) { ui_entry(UI_ID(SECRET, 0), x + 50, y + 5, right - x - 92, 32, &password, password_focus, "Password", 0, reveal ? 0 : UI_SECRET); ui_icon_button(UI_ID(REVEAL, 0), right - 38, y + 6, 30, reveal ? G_EYE_OFF : G_EYE, 0, reveal ? "Hide the password" : "Show the password"); } else ui_txt_fit(x + 50, y + 20, right - x - 60, n->current ? "This network is in use." : n->saved ? "The password is saved." : "Anyone nearby can read what is sent without encryption.", 12, 0, UI_SUB);
        y += open_h;
    }
    if (!net_count) y += 80;
    return set_note(x, y + 12, w, G_INFO, UI_FAINT, "Saved networks are joined by themselves after starting.");
}
static void join(void) {
    if (selected < 0 || selected >= net_count) return;
    struct wifi_net n = nets[selected]; char c[64]; int id;
    if (n.saved && !password.text[0] && ensure_supplicant() && (id = saved_id(n.ssid)) >= 0) {   /* the saved password */
        snprintf(c, sizeof(c), "SELECT_NETWORK %d", id); bool ok = wpa_ok(c); wpa_ok("ENABLE_NETWORK all no-connect"); snprintf(wifi_message, sizeof(wifi_message), ok ? "Connecting to %s..." : "Could not connect to %s", n.ssid);
    } else wifi_connect(n.ssid, password.text, n.security);
    explicit_bzero(&password, sizeof(password)); password_focus = false; tell(); aurora_wifi_refresh();
}
static void forget(bool yes) { if (yes && selected >= 0 && selected < net_count) { char ssid[33]; memcpy(ssid, nets[selected].ssid, sizeof(ssid)); wifi_forget(ssid); tell(); aurora_wifi_refresh(); } }
static void click(int id, int x, int y) {
    (void)y; int i = UI_INDEX(id); password_focus = false; char text[120];
    switch (UI_KIND(id)) {
    case SCAN: scan(true); break;
    case NET: if (i >= net_count) break; explicit_bzero(&password, sizeof(password)); selected = selected == i ? -1 : i; password_focus = selected == i && !nets[i].saved && strcmp(nets[i].security, "Open"); break;
    case SECRET: password_focus = true; ui_edit_click(&password, id, x); break;
    case REVEAL: reveal = !reveal; password_focus = true; break;
    case CONNECT: join(); break;
    case FORGET: snprintf(text, sizeof(text), "Forget \"%.40s\"?", nets[selected].ssid); ui_ask(text, "Its password has to be typed again the next time.", "Forget", UI_DANGER, forget); break;
    }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (!password_focus) return false;
    if (sym == XKB_KEY_Escape) { password_focus = false; selected = -1; return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (strlen(password.text) >= 8) join(); else settings_message("The password has at least 8 characters."); return true; }
    ui_edit_key(&password, sym, mods, utf8); return true;
}
static bool tick(void) { if (app_ms() - refreshed_ms < 3000) return false; refreshed_ms = app_ms(); aurora_wifi_refresh(); return true; }
const struct settings_page settings_wifi = {"wifi", "Wi-Fi", G_WIFI, 0x5AA9FF, "wireless wlan internet password", enter, leave, draw, NULL, click, NULL, key, tick};
