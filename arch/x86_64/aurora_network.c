/* Aurora "Network" settings (an aurora-app tool: `aurora-app network`), and the boot step that applies the saved
 * settings (`aurora-app network --apply`, started once by the desktop).
 *
 * Status: every interface (link state, MAC, IPv4 and IPv6 addresses with their kind), the default routes of both
 * families, the DNS servers in use (/etc/resolv.conf as the kernel generates it) and VPN interfaces (WireGuard, TUN).
 * Settings, saved by the root network service nexus-netd in /etc/nexus/network.conf (key=value, netcfg.h) and applied
 * at once and at every boot:
 *   dhcp=0|1            the kernel's DHCPv4 client (/proc/sys/net/nexus/dhcp)
 *   static4=A.B.C.D/N G a static IPv4 address and default gateway on eth0 when DHCP is off (rtnetlink)
 *   slaac=0|1           automatic IPv6 on eth0 (accept_ra + autoconf); 0 removes the RA-made addresses, default
 *                       routes and RA/DHCPv6 DNS servers
 *   static6=A/N G       a static IPv6 address (prefix 64 if omitted) and optional default gateway (link-local is fine)
 *                       on eth0, with or without slaac; a replaced static setting (IPv4 or IPv6) is removed
 *   dns=...             static DNS servers (IPv4 and/or IPv6) and "search=" domains (/proc/sys/net/nexus/dns); empty: automatic
 *   firewall=0|1        stateful inbound filter: ct established/related, loopback, ICMPv6 (ND, PMTU) and DHCPv6
 *                       accepted, invalid and everything else dropped; outbound allowed
 *   allow_tcp=22,80     services accepted inbound while the firewall is on
 * The firewall is an nf_tables table "inet nexus" built directly over nfnetlink (no nft binary needed); its text form
 * is written to /etc/nftables.conf when that file is absent or ours, so Debian's `nft -f /etc/nftables.conf` loads the
 * same rules (netcfg.c). The session has no network administration rights (wave 3): Apply sends the settings to
 * nexus-netd (root), which asks nexus-polkitd (org.nexus.network.configure, auth_admin_keep); "AUTH-REQUIRED" opens the
 * Aurora authentication dialog and the request is repeated. `aurora-app network --apply` asks nexus-netd to apply the
 * saved settings; without nexus-netd (an older disk) it applies them itself, which needs root (Aurora's root phase).
 * Wi-Fi: the "Wi-Fi" segment shows aurora_wifi.c's page (networks, password, Connect/Forget/Scan over wpa_supplicant). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

#include "netcfg.c"   /* the settings engine and the nexus-netd client, shared with nexus-netd (netcfg.h) */

static struct netcfg conf;
static char status_lines[48][120]; static int status_count;
static char message[200];
static int focus = -1;                          /* 0 static4, 1 dns, 2 allow_tcp */
static uint64_t refreshed_ms;
static int win = -1;
static bool wifi_page;                          /* the Wi-Fi segment (aurora_wifi.c) */
void aurora_wifi_refresh(void); void aurora_wifi_draw(int x, int y, int w, int cy); bool aurora_wifi_click(int px, int py);
bool aurora_wifi_key(char k); void aurora_wifi_boot(void);

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

/* The system settings; before nexus-netd imported them, the session's own copy (FAT32 desktops) wins. */
static void load_settings(struct netcfg* s) {
    netcfg_defaults(s); netcfg_load_file(s, NETCFG_CONF);
    if (!netd_available()) netcfg_load_file(s, NETCFG_USER_CONF);
}
/* Apply through nexus-netd (authorization: the broker, the dialog on AUTH-REQUIRED) */
static void apply_settings(const struct netcfg* s) {
    char request[900], text[700]; netcfg_format(s, text, sizeof(text));
    char* body = strchr(text, '\n'); snprintf(request, sizeof(request), "SET\n%sEND\n", body ? body + 1 : text);
    char reply[300];
    if (!netd_request(request, reply, sizeof(reply), true, "Network")) { snprintf(message, sizeof(message), "The network service (nexus-netd) is not running: nothing changed"); return; }
    reply[strcspn(reply, "\n")] = 0;
    if (!strncmp(reply, "OK ", 3)) snprintf(message, sizeof(message), "%s", reply + 3);
    else if (!strncmp(reply, "DENIED cancelled", 16)) snprintf(message, sizeof(message), "Not changed: authentication cancelled");
    else if (!strncmp(reply, "DENIED", 6)) snprintf(message, sizeof(message), "Not allowed: %s", reply + 7);
    else if (!strncmp(reply, "INVALID", 7)) snprintf(message, sizeof(message), "Invalid setting: %s", reply + 8);
    else snprintf(message, sizeof(message), "Failed: %s", reply);
}
int aurora_network_apply(void) {
    char reply[300];
    if (netd_request("APPLY\n", reply, sizeof(reply), false, NULL)) {   /* nexus-netd applied them at its start: once more */
        reply[strcspn(reply, "\n")] = 0; printf("[64] NETWORK SETTINGS APPLIED by nexus-netd: %s\n", reply); fflush(stdout);
        return strncmp(reply, "OK", 2) ? 1 : 0;
    }
    struct netcfg s; load_settings(&s);   /* no service (an older disk): only root can (Aurora's root phase) */
    char why[64]; if (netcfg_validate(&s, why, sizeof(why))) { printf("[64] NETWORK SETTINGS invalid (%s): defaults\n", why); netcfg_defaults(&s); }
    int errors = netcfg_apply(&s, true, NULL, message, sizeof(message));
    aurora_wifi_boot();                          /* saved Wi-Fi networks reconnect */
    printf("[64] NETWORK SETTINGS APPLIED dhcp=%d static4=%s dns=%s firewall=%d allow_tcp=%s slaac=%d static6=%s errors=%d %s\n",
           s.dhcp, s.static4[0] ? s.static4 : "-", s.dns[0] ? s.dns : "-", s.firewall, s.allow_tcp, s.slaac, s.static6[0] ? s.static6 : "-",
           errors, errors ? message : "");
    fflush(stdout); return errors ? 1 : 0;
}

/* ---- status ---- */
static void line(const char* format, const char* a, const char* b, const char* c) {
    if (status_count >= 48) return;
    snprintf(status_lines[status_count++], sizeof(status_lines[0]), format, a ? a : "", b ? b : "", c ? c : "");
}
static const char* kind_of(const char* name) {
    if (!strncmp(name, "wg", 2)) return "WireGuard VPN"; if (!strncmp(name, "tun", 3) || !strncmp(name, "tap", 3)) return "tunnel"; return NULL;
}
static void refresh(void) {
    status_count = 0;
    struct ifaddrs* list = NULL; char names[16][IFNAMSIZ]; int name_count = 0;
    if (getifaddrs(&list) == 0) {
        for (struct ifaddrs* i = list; i; i = i->ifa_next) {
            bool seen = false; for (int k = 0; k < name_count; k++) if (!strcmp(names[k], i->ifa_name)) seen = true;
            if (!seen && name_count < 16) strcpy(names[name_count++], i->ifa_name);
        }
        for (int k = 0; k < name_count; k++) {
            if (!strcmp(names[k], "lo")) continue;
            unsigned flags = 0; for (struct ifaddrs* i = list; i; i = i->ifa_next) if (!strcmp(i->ifa_name, names[k])) flags = i->ifa_flags;
            const char* state = !(flags & IFF_UP) ? "off" : (flags & IFF_RUNNING) ? "connected" : "no link";
            const char* kind = kind_of(names[k]);
            char head[64]; snprintf(head, sizeof(head), "%s%s%s", names[k], kind ? "  " : "", kind ? kind : "");
            line("%s: %s", head, state, NULL);
            for (struct ifaddrs* i = list; i; i = i->ifa_next) {
                if (strcmp(i->ifa_name, names[k]) || !i->ifa_addr) continue;
                char text[INET6_ADDRSTRLEN] = ""; int plen = 0;
                if (i->ifa_addr->sa_family == AF_INET) {
                    inet_ntop(AF_INET, &((struct sockaddr_in*)i->ifa_addr)->sin_addr, text, sizeof(text));
                    if (i->ifa_netmask) { uint32_t m = ntohl(((struct sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr); while (m & 0x80000000U) { plen++; m <<= 1; } }
                    char t[64]; snprintf(t, sizeof(t), "%s/%d", text, plen); line("    IPv4  %s%s", t, conf.dhcp && !strcmp(names[k], "eth0") ? "  (DHCP)" : "", NULL);
                } else if (i->ifa_addr->sa_family == AF_INET6) {
                    struct in6_addr* a = &((struct sockaddr_in6*)i->ifa_addr)->sin6_addr;
                    inet_ntop(AF_INET6, a, text, sizeof(text));
                    const char* scope = IN6_IS_ADDR_LINKLOCAL(a) ? "  link-local" : (a->s6_addr[0] & 0xFE) == 0xFC ? "  unique-local" : "  global";
                    line("    IPv6  %s%s", text, scope, NULL);
                }
            }
        }
        freeifaddrs(list);
    }
    FILE* f = fopen("/proc/net/route", "r");
    if (f) {
        char l[256]; while (fgets(l, sizeof(l), f)) { char ifn[32]; unsigned dst, gw; if (sscanf(l, "%31s %x %x", ifn, &dst, &gw) == 3 && dst == 0) {
            struct in_addr g = {gw}; char t[INET_ADDRSTRLEN]; inet_ntop(AF_INET, &g, t, sizeof(t)); line("Default IPv4 route: via %s dev %s", t, ifn, NULL); } }
        fclose(f);
    }
    f = fopen("/proc/net/ipv6_route", "r");
    if (f) {
        char l[512]; while (fgets(l, sizeof(l), f)) {
            char dst[40], dplen[4], src[40], splen[4], next[40], ifn[32]; unsigned metric, refs, use, flags;
            if (sscanf(l, "%32s %2s %32s %2s %32s %x %x %x %x %31s", dst, dplen, src, splen, next, &metric, &refs, &use, &flags, ifn) == 10 &&
                !strcmp(dst, "00000000000000000000000000000000") && !strcmp(dplen, "00") && strcmp(ifn, "lo")) {
                struct in6_addr a; for (int i = 0; i < 16; i++) { unsigned v; sscanf(next + 2 * i, "%2x", &v); a.s6_addr[i] = (uint8_t)v; }
                char t[INET6_ADDRSTRLEN]; inet_ntop(AF_INET6, &a, t, sizeof(t)); line("Default IPv6 route: via %s dev %s", t, ifn, NULL); break;
            }
        }
        fclose(f);
    }
    f = fopen("/etc/resolv.conf", "r");
    if (f) { char l[256]; while (fgets(l, sizeof(l), f)) { l[strcspn(l, "\r\n")] = 0; if (!strncmp(l, "nameserver ", 11)) line("DNS server: %s", l + 11, NULL, NULL); else if (!strncmp(l, "search ", 7)) line("Search domains: %s", l + 7, NULL, NULL); } fclose(f); }
    refreshed_ms = now_ms();
}

/* ---- the window ---- */
#define ROW 22
#define FIELDS 4
#define TOGGLES 3
static int field_y[FIELDS], toggle_y[TOGGLES], apply_y, apply_x;
static char* field_text(int i) { return i == 0 ? conf.static4 : i == 1 ? conf.static6 : i == 2 ? conf.dns : conf.allow_tcp; }
static unsigned field_size(int i) { return i == 0 ? sizeof(conf.static4) : i == 1 ? sizeof(conf.static6) : i == 2 ? sizeof(conf.dns) : sizeof(conf.allow_tcp); }
static void draw(int id, int ccx, int ccy, int ccw, int cch) {
    (void)ccx; (void)ccy; (void)ccw; (void)cch;
    int x, y, w, h; if (!appui_content(id, &x, &y, &w, &h)) return;
    appui_px_fill(x, y, w, h, APPUI_BG);
    int cx = x + 18, cy = y + 14;
    appui_px_text(cx, cy, "Network", APPUI_F_TITLE, APPUI_TEXT);
    static const char* const segments[2] = {"Wired", "Wi-Fi"}; appui_px_segment(x + w - 200, cy, 180, 26, segments, 2, wifi_page ? 1 : 0);
    cy += 34;
    if (wifi_page) { aurora_wifi_draw(x, y, w, cy); return; }
    appui_px_card(cx - 8, cy - 6, w - 20, ROW * (status_count > 12 ? 12 : status_count) + 16, 10, APPUI_PANEL);
    for (int i = 0; i < status_count && i < 12; i++) { appui_px_text(cx, cy, status_lines[i], i && status_lines[i][0] == ' ' ? APPUI_F_SMALL : APPUI_F_BODY, status_lines[i][0] == ' ' ? APPUI_SUBTLE : APPUI_TEXT); cy += ROW; }
    cy += 24;
    const char* toggles[TOGGLES] = {"Automatic IPv4 (DHCP)", "Automatic IPv6 (router advertisements)", "Firewall (block unsolicited inbound traffic)"};
    bool values[TOGGLES] = {conf.dhcp, conf.slaac, conf.firewall};
    for (int i = 0; i < TOGGLES; i++) {
        toggle_y[i] = cy - y; appui_px_text(cx, cy + 3, toggles[i], APPUI_F_BODY, APPUI_TEXT); appui_px_toggle(x + w - 70, cy, values[i]); cy += 32;
    }
    const char* labels[FIELDS] = {"Static IPv4 (address/prefix gateway)", "Static IPv6 (address/prefix gateway)", "DNS servers, IPv4 or IPv6 (empty: automatic)",
                                  "Allowed inbound TCP ports"};
    for (int i = 0; i < FIELDS; i++) {
        appui_px_text(cx, cy, labels[i], APPUI_F_SMALL, i == 0 && conf.dhcp ? APPUI_FAINT : APPUI_SUBTLE); cy += 18;
        field_y[i] = cy - y; appui_px_field(cx, cy, w - 40, 28, field_text(i), focus == i); cy += 38;
    }
    apply_x = w - 140; apply_y = cy - y; appui_px_button(x + apply_x, cy, 110, 30, "Apply", true);
    if (message[0]) appui_px_text(cx, cy + 8, message, APPUI_F_SMALL, strstr(message, "fail") || strstr(message, ":") ? APPUI_ORANGE : APPUI_GREEN);
}
static void apply_now(void) {
    message[0] = 0;
    char why[64]; if (netcfg_validate(&conf, why, sizeof(why))) snprintf(message, sizeof(message), "Invalid setting: %s", why);
    else apply_settings(&conf);
    refresh();
}
static void click(int id, int px, int py) {
    (void)id; int w = 0, h = 0, x, y; appui_content(win, &x, &y, &w, &h);
    if (py >= 14 && py < 40 && px >= w - 200 && px < w - 20) { wifi_page = px >= w - 110; if (wifi_page) aurora_wifi_refresh(); return; }
    if (wifi_page) { aurora_wifi_click(px, py); aurora_wifi_refresh(); return; }
    for (int i = 0; i < TOGGLES; i++) if (py >= toggle_y[i] && py < toggle_y[i] + 22 && px >= w - 70 && px < w - 30) {
        if (i == 0) conf.dhcp = !conf.dhcp; else if (i == 1) conf.slaac = !conf.slaac; else conf.firewall = !conf.firewall;
        apply_now(); return;
    }
    focus = -1;
    for (int i = 0; i < FIELDS; i++) if (py >= field_y[i] && py < field_y[i] + 28) focus = i;
    if (py >= apply_y && py < apply_y + 30 && px >= apply_x && px < apply_x + 110) apply_now();
}
static void key(int id, char k) {
    (void)id;
    if (wifi_page) { aurora_wifi_key(k); return; }
    if (k == '\t') { focus = (focus + 1) % FIELDS; return; }
    if (focus < 0) return;
    char* t = field_text(focus); size_t n = strlen(t);
    if (k == '\n') { apply_now(); return; }
    if (k == '\b' || k == 127) { if (n) t[n - 1] = 0; return; }
    if ((unsigned char)k >= 32 && (unsigned char)k < 127 && n + 1 < field_size(focus)) { t[n] = k; t[n + 1] = 0; }
}
int aurora_network_open(void) {
    load_settings(&conf); refresh();
    win = window_create("Network", 40, 2, 76, 50, draw, key);
    if (win >= 0) window_set_on_click(win, click);
    return win;
}
bool aurora_network_tick(void) { if (win < 0 || now_ms() - refreshed_ms < 3000) return false; refresh(); if (wifi_page) aurora_wifi_refresh(); return true; }
