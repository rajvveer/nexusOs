/* Settings > Network (also the application `aurora-app network`), and the boot step that applies the saved settings
 * (`aurora-app network --apply`, started once by the desktop).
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
 * same rules (netcfg.c). The session has no network administration rights: Apply sends the settings to nexus-netd (root),
 * which asks nexus-polkitd (org.nexus.network.configure, auth_admin_keep); "AUTH-REQUIRED" opens the Aurora
 * authentication dialog and the request is repeated. `aurora-app network --apply`: nexus-netd applied the saved settings
 * at its start, and does it once more for root; without nexus-netd (an older disk) it applies them itself, which needs
 * root (Aurora's root phase).
 * Wi-Fi is aurora_wifi.c, Bluetooth aurora_bluetooth.c. */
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
#include <xkbcommon/xkbcommon.h>
#include "aurora_host.h"
#include "aurora_settings.h"
#include "aurora_ui.h"

#include "netcfg.c"   /* the settings engine and the nexus-netd client, shared with nexus-netd (netcfg.h) */

static struct netcfg conf;
static char message[300];
static uint64_t refreshed_ms;
void aurora_wifi_boot(void);

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

/* The system settings; without nexus-netd the session's own copy (FAT32 desktops) wins, but root never reads that one. */
static void load_settings(struct netcfg* s) {
    netcfg_defaults(s); netcfg_load_file(s, NETCFG_CONF);
    if (geteuid() != 0 && !netd_available()) netcfg_load_file(s, NETCFG_USER_CONF);
}
/* Apply through nexus-netd (authorization: the broker, the dialog on AUTH-REQUIRED) */
static bool apply_settings(const struct netcfg* s) {
    char request[900], text[700]; netcfg_format(s, text, sizeof(text));
    char* body = strchr(text, '\n'); snprintf(request, sizeof(request), "SET\n%sEND\n", body ? body + 1 : text);
    char reply[300];
    if (!netd_request(request, reply, sizeof(reply), true, "Network")) { snprintf(message, sizeof(message), "The network service is not running: nothing was changed."); return false; }
    reply[strcspn(reply, "\n")] = 0;
    if (!strncmp(reply, "OK ", 3)) { snprintf(message, sizeof(message), "%s", reply + 3); return true; }
    if (!strncmp(reply, "DENIED cancelled", 16)) snprintf(message, sizeof(message), "Nothing was changed.");
    else if (!strncmp(reply, "DENIED", 6)) snprintf(message, sizeof(message), "Not allowed: %s", reply + 7);
    else if (!strncmp(reply, "INVALID", 7)) snprintf(message, sizeof(message), "Invalid setting: %s", reply + 8);
    else snprintf(message, sizeof(message), "Failed: %s", reply);
    return false;
}
int aurora_network_apply(void) {
    char reply[300];
    if (geteuid() != 0 && netd_available()) { puts("[64] NETWORK SETTINGS APPLIED by nexus-netd at its start"); fflush(stdout); return 0; }   /* (it answers only after that; once more is a change that needs an authorization) */
    if (netd_request("APPLY\n", reply, sizeof(reply), false, NULL)) {
        reply[strcspn(reply, "\n")] = 0; printf("[64] NETWORK SETTINGS APPLIED by nexus-netd: %s\n", reply); fflush(stdout);
        return strncmp(reply, "OK", 2) ? 1 : 0;
    }
    struct netcfg s; load_settings(&s);   /* no service (an older disk): only root can (Aurora's root phase) */
    char why[64]; if (netcfg_validate(&s, why, sizeof(why))) { printf("[64] NETWORK SETTINGS invalid (%s): defaults\n", why); netcfg_defaults(&s); }
    int errors = netcfg_apply(&s, true, NULL, message, sizeof(message));
    if (geteuid() != 0) aurora_wifi_boot();      /* saved Wi-Fi networks reconnect (their file is the user's: no wpa_supplicant of root's reads it) */
    printf("[64] NETWORK SETTINGS APPLIED dhcp=%d static4=%s dns=%s firewall=%d allow_tcp=%s slaac=%d static6=%s errors=%d %s\n",
           s.dhcp, s.static4[0] ? s.static4 : "-", s.dns[0] ? s.dns : "-", s.firewall, s.allow_tcp, s.slaac, s.static6[0] ? s.static6 : "-",
           errors, errors ? message : "");
    fflush(stdout); return errors ? 1 : 0;
}

/* ---- status ---- */
struct link { char name[IFNAMSIZ], mac[18], v4[3][24], v6[4][52]; int v4s, v6s; bool up, running, vpn; };
static struct link links[8]; static int link_count; static char router4[INET_ADDRSTRLEN], router6[INET6_ADDRSTRLEN], servers[200], domains[120], route_link[IFNAMSIZ];
static const char* kind_of(const char* name) {
    if (!strncmp(name, "wg", 2)) return "WireGuard VPN";
    if (!strncmp(name, "tun", 3) || !strncmp(name, "tap", 3)) return "VPN tunnel";
    if (!strncmp(name, "wl", 2)) return "Wi-Fi";
    return !strncmp(name, "eth", 3) || !strncmp(name, "en", 2) ? "Ethernet" : "Network";
}
static void refresh(void) {
    memset(links, 0, sizeof(links)); link_count = 0; router4[0] = router6[0] = servers[0] = domains[0] = route_link[0] = 0;
    struct ifaddrs* list = NULL;
    if (getifaddrs(&list) == 0) {
        for (struct ifaddrs* i = list; i; i = i->ifa_next) {
            if (!strcmp(i->ifa_name, "lo")) continue;
            struct link* l = NULL; for (int k = 0; k < link_count; k++) if (!strcmp(links[k].name, i->ifa_name)) l = &links[k];
            if (!l) { if (link_count == 8) continue; l = &links[link_count++]; snprintf(l->name, sizeof(l->name), "%s", i->ifa_name); l->vpn = strstr(kind_of(l->name), "VPN") != NULL;
                char path[80], mac[32] = ""; snprintf(path, sizeof(path), "/sys/class/net/%s/address", l->name); FILE* f = fopen(path, "r"); if (f) { if (!fgets(mac, sizeof(mac), f)) mac[0] = 0; fclose(f); }
                mac[strcspn(mac, "\n")] = 0;
                if (!mac[0]) { struct ifreq q; memset(&q, 0, sizeof(q)); memcpy(q.ifr_name, l->name, IFNAMSIZ); int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0); if (fd >= 0) { if (!ioctl(fd, SIOCGIFHWADDR, &q)) { const unsigned char* m = (const unsigned char*)q.ifr_hwaddr.sa_data; snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]); } close(fd); } }
                snprintf(l->mac, sizeof(l->mac), "%.17s", mac); }
            l->up = i->ifa_flags & IFF_UP; l->running = l->up && (i->ifa_flags & IFF_RUNNING); if (!i->ifa_addr) continue;
            char text[INET6_ADDRSTRLEN] = "";
            if (i->ifa_addr->sa_family == AF_INET && l->v4s < 3) {
                int plen = 0; inet_ntop(AF_INET, &((struct sockaddr_in*)i->ifa_addr)->sin_addr, text, sizeof(text));
                if (i->ifa_netmask) { uint32_t m = ntohl(((struct sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr); while (m & 0x80000000U) { plen++; m <<= 1; } }
                snprintf(l->v4[l->v4s++], sizeof(l->v4[0]), "%.15s/%d", text, plen);
            } else if (i->ifa_addr->sa_family == AF_INET6 && l->v6s < 4) {
                const struct in6_addr* a = &((struct sockaddr_in6*)i->ifa_addr)->sin6_addr; inet_ntop(AF_INET6, a, text, sizeof(text)); snprintf(l->v6[l->v6s++], sizeof(l->v6[0]), "%s%s", text, IN6_IS_ADDR_LINKLOCAL(a) ? " (local)" : "");
            }
        }
        freeifaddrs(list);
    }
    FILE* f = fopen("/proc/net/route", "r");
    if (f) {
        char l[256]; while (fgets(l, sizeof(l), f)) { char ifn[32]; unsigned dst, gw; if (sscanf(l, "%31s %x %x", ifn, &dst, &gw) == 3 && dst == 0 && !router4[0]) { struct in_addr g = {gw}; inet_ntop(AF_INET, &g, router4, sizeof(router4)); snprintf(route_link, sizeof(route_link), "%.15s", ifn); } }
        fclose(f);
    }
    f = fopen("/proc/net/ipv6_route", "r");
    if (f) {
        char l[512]; while (fgets(l, sizeof(l), f)) {
            char dst[40], dplen[4], src[40], splen[4], next[40], ifn[32]; unsigned metric, refs, use, flags;
            if (sscanf(l, "%32s %2s %32s %2s %32s %x %x %x %x %31s", dst, dplen, src, splen, next, &metric, &refs, &use, &flags, ifn) == 10 &&
                !strcmp(dst, "00000000000000000000000000000000") && !strcmp(dplen, "00") && strcmp(ifn, "lo")) {
                struct in6_addr a; for (int i = 0; i < 16; i++) { unsigned v; sscanf(next + 2 * i, "%2x", &v); a.s6_addr[i] = (uint8_t)v; }
                inet_ntop(AF_INET6, &a, router6, sizeof(router6)); break;
            }
        }
        fclose(f);
    }
    f = fopen("/etc/resolv.conf", "r");
    if (f) {
        char l[256]; while (fgets(l, sizeof(l), f)) { l[strcspn(l, "\r\n")] = 0; size_t n = strlen(servers); if (!strncmp(l, "nameserver ", 11)) snprintf(servers + n, sizeof(servers) - n, "%s%s", n ? ", " : "", l + 11); else if (!strncmp(l, "search ", 7)) snprintf(domains, sizeof(domains), "%s", l + 7); }
        fclose(f);
    }
    refreshed_ms = now_ms();
}

/* ---- the page ---- */
enum { DHCP = 1, SLAAC, WALL, FIELD, APPLY, UNDO };
enum { ADDRESS4, ROUTER4, ADDRESS6, ROUTER6, DNS, PORTS, FIELDS };
static struct ui_edit fields[FIELDS]; static int focus = -1; static bool edited, reveal_focus;
static void reveal_row(int field, int y) {
    if (reveal_focus && focus == field) { reveal_focus = false; settings_show_row(y, SET_ROW); }
}
static void split(const char* pair, struct ui_edit* a, struct ui_edit* b) { char text[120]; snprintf(text, sizeof(text), "%s", pair); char* gap = strchr(text, ' '); if (gap) { *gap++ = 0; while (*gap == ' ') gap++; } ui_edit_set(a, text); ui_edit_set(b, gap ? gap : ""); }
static void fill(void) { split(conf.static4, &fields[ADDRESS4], &fields[ROUTER4]); split(conf.static6, &fields[ADDRESS6], &fields[ROUTER6]); ui_edit_set(&fields[DNS], conf.dns); ui_edit_set(&fields[PORTS], conf.allow_tcp); edited = false; }
static bool valid(int family, const char* text, bool prefix) {   /* "" is fine */
    char copy[80]; if (!text[0]) return true; if (strlen(text) >= sizeof(copy)) return false;
    strcpy(copy, text); char* slash = strchr(copy, '/'); if (slash) { if (!prefix) return false; *slash = 0; char* end; long n = strtol(slash + 1, &end, 10); if (*end || end == slash + 1 || n < 1 || n > (family == AF_INET ? 32 : 128)) return false; }
    struct in6_addr a; return inet_pton(family, copy, &a) == 1;
}
static const char* fault(void) {   /* what is wrong with the fields that are shown */
    if (!conf.dhcp && !valid(AF_INET, fields[ADDRESS4].text, true)) return "The IPv4 address looks like 192.168.1.20/24.";
    if (!conf.dhcp && !valid(AF_INET, fields[ROUTER4].text, false)) return "The IPv4 router looks like 192.168.1.1.";
    if (!conf.dhcp && fields[ROUTER4].text[0] && !fields[ADDRESS4].text[0]) return "The router needs an IPv4 address of this computer as well.";
    if (!valid(AF_INET6, fields[ADDRESS6].text, true)) return "The IPv6 address looks like 2001:db8::20/64.";
    if (!valid(AF_INET6, fields[ROUTER6].text, false)) return "The IPv6 router looks like fe80::1.";
    if (fields[ROUTER6].text[0] && !fields[ADDRESS6].text[0]) return "The router needs an IPv6 address of this computer as well.";
    char list[1024]; snprintf(list, sizeof(list), "%s", fields[DNS].text);
    for (char* save = NULL, *t = strtok_r(list, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) if (strncmp(t, "search=", 7) && !valid(AF_INET, t, false) && !valid(AF_INET6, t, false)) return "DNS servers are addresses, for example 1.1.1.1, 2606:4700:4700::1111.";
    snprintf(list, sizeof(list), "%s", fields[PORTS].text);
    for (char* save = NULL, *t = strtok_r(list, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) { char* end; long n = strtol(t, &end, 10); if (*end || n < 1 || n > 65535) return "Ports are numbers from 1 to 65535, for example 22, 80."; }
    return NULL;
}
static bool join(char* out, size_t size, const struct ui_edit* a, const struct ui_edit* b) { return (size_t)snprintf(out, size, "%s%s%s", a->text, b->text[0] ? " " : "", b->text) < size; }
static void apply_now(void) {
    const char* wrong = fault(); if (wrong) { settings_message(wrong); return; }
    struct netcfg next = conf; bool fits = join(next.static4, sizeof(next.static4), &fields[ADDRESS4], &fields[ROUTER4]) && join(next.static6, sizeof(next.static6), &fields[ADDRESS6], &fields[ROUTER6]) &&
        (size_t)snprintf(next.dns, sizeof(next.dns), "%s", fields[DNS].text) < sizeof(next.dns) && (size_t)snprintf(next.allow_tcp, sizeof(next.allow_tcp), "%s", fields[PORTS].text) < sizeof(next.allow_tcp);
    if (!fits) { settings_message("One of the fields is too long."); return; }
    char why[64]; if (netcfg_validate(&next, why, sizeof(why))) { snprintf(message, sizeof(message), "This does not work: %s", why); settings_message(message); return; }
    if (!apply_settings(&next)) { settings_message(message); load_settings(&conf); fill(); focus = -1; refresh(); return; }   /* the switches show what is in effect */
    conf = next;
    printf("[64] NETWORK SETTINGS SAVED dhcp=%d static4=%s slaac=%d static6=%s dns=%s firewall=%d allow_tcp=%s %s\n", conf.dhcp, conf.static4, conf.slaac, conf.static6, conf.dns, conf.firewall, conf.allow_tcp, message); fflush(stdout);
    settings_message(message); fill(); focus = -1; refresh();
}
static int entry(int x, int y, int w, const char* label, const char* detail, int field, const char* hint, bool dim) {
    reveal_row(field, y);
    int fw = w > 520 ? 290 : 230; set_line(x, y, w); set_row(x, y, w, SET_ROW, label, detail, fw); ui_entry(UI_ID(FIELD, field), x + w - 12 - fw, y + 9, fw, 32, &fields[field], focus == field && !dim, hint, 0, 0); return y + SET_ROW;
}
static int fact(int x, int y, int w, const char* label, const char* value, bool first) {
    if (!first) set_line(x, y, w);
    ui_txt(x + 16, y + 20, label, 13, 0, UI_SUB); int vw = ui_txt_w(value, 13, 0), room = w - 32 - 140; ui_txt_fit(x + w - 16 - (vw < room ? vw : room), y + 20, room, value, 13, 0, UI_TEXT); return y + 40;
}
static int connection(int x, int y, int w, const struct link* l) {
    bool on = l->running, main = !strcmp(l->name, route_link); const char* kind = kind_of(l->name); char title[80], text[120]; snprintf(title, sizeof(title), "%s", kind);
    snprintf(text, sizeof(text), "%s", !l->up ? "Switched off" : !on ? (l->vpn ? "Not connected" : "No cable or no signal") : l->v4s || l->v6s ? (main ? "Connected to the internet" : "Connected") : "Connected, waiting for an address");
    int rows = 1 + (l->v4s > 0) + (main && router4[0]) + (main && router6[0]) + (main && servers[0]) + (main && domains[0]) + (l->mac[0] != 0); int six = l->v6s ? 40 + (l->v6s - 1) * 20 : 0; ui_card(x, y, w, 76 + (rows - 1) * 40 + six + 4);
    set_badge(x + 16, y + 18, 40, l->vpn ? G_SHIELD : !strncmp(l->name, "wl", 2) ? G_WIFI : G_CABLE, on ? 0x34C759 : 0x64697A); ui_txt_fit(x + 70, y + 28, w - 160, title, 15, 1, UI_TEXT);
    ui_dot(x + 74, y + 49, 4, on && (l->v4s || l->v6s) ? UI_GREEN : on ? UI_ORANGE : UI_FAINT); ui_txt_fit(x + 85, y + 49, w - 175, text, 12, 0, UI_SUB); ui_txt_r(x + w - 16, y + 38, l->name, 12, 0, UI_FAINT); y += 76;
    char all[200] = ""; for (int i = 0; i < l->v4s; i++) snprintf(all + strlen(all), sizeof(all) - strlen(all), "%s%s", i ? ", " : "", l->v4[i]); if (all[0]) y = fact(x, y, w, "IPv4 address", all, false);
    if (main && router4[0]) y = fact(x, y, w, "Router", router4, false);
    if (l->v6s) { set_line(x, y, w); for (int i = 0; i < l->v6s; i++) fact(x, y + i * 20, w, i ? "" : l->v6s > 1 ? "IPv6 addresses" : "IPv6 address", l->v6[i], true); y += 40 + (l->v6s - 1) * 20; }
    if (main && router6[0]) y = fact(x, y, w, "IPv6 router", router6, false);
    if (main && servers[0]) y = fact(x, y, w, "DNS servers", servers, false);
    if (main && domains[0]) y = fact(x, y, w, "Search domains", domains, false);
    if (l->mac[0]) y = fact(x, y, w, "Hardware address", l->mac, false);
    return y + 4;
}
static int draw(int x, int y, int w) {
    if (!link_count) { ui_empty(x + w / 2, y + 100, G_CABLE, "No network device", "Connect a cable or a USB network adapter."); y += 190; }
    for (int i = 0; i < link_count; i++) y = connection(x, y, w, &links[i]) + 14;
    y += 12; int right = x + w - 16; char text[80];
    y = set_head(x, y, w, "IPv4", NULL); ui_card(x, y, w, (conf.dhcp ? 1 : 3) * SET_ROW); set_row(x, y, w, SET_ROW, "Automatic", conf.dhcp ? "The router gives this computer its address (DHCP)" : "Off: the address below is used", 44); ui_switch(UI_ID(DHCP, 0), right - 38, y + 14, conf.dhcp, 0); y += SET_ROW;
    if (!conf.dhcp) { y = entry(x, y, w, "Address", NULL, ADDRESS4, "192.168.1.20/24", false); y = entry(x, y, w, "Router", NULL, ROUTER4, "192.168.1.1", false); }
    y = set_head(x, y + SET_GAP, w, "IPv6", NULL); ui_card(x, y, w, 3 * SET_ROW); set_row(x, y, w, SET_ROW, "Automatic", "The router announces the addresses", 44); ui_switch(UI_ID(SLAAC, 0), right - 38, y + 14, conf.slaac, 0); y += SET_ROW;
    y = entry(x, y, w, "Address", conf.slaac ? "In addition, if you need one" : NULL, ADDRESS6, conf.slaac ? "None" : "2001:db8::20/64", false); y = entry(x, y, w, "Router", NULL, ROUTER6, "None", false);
    y = set_head(x, y + SET_GAP, w, "Names and safety", NULL); reveal_row(DNS, y); ui_card(x, y, w, (conf.firewall ? 3 : 2) * SET_ROW); int fw = w > 520 ? 290 : 230; set_row(x, y, w, SET_ROW, "DNS servers", "They turn names into addresses", fw); ui_entry(UI_ID(FIELD, DNS), x + w - 12 - fw, y + 9, fw, 32, &fields[DNS], focus == DNS, "Automatic", 0, 0); y += SET_ROW;
    set_line(x, y, w); set_row(x, y, w, SET_ROW, "Firewall", conf.firewall ? "On: nobody reaches this computer unasked" : "Off: every connection from outside is accepted", 44); ui_switch(UI_ID(WALL, 0), right - 38, y + 14, conf.firewall, 0); y += SET_ROW;
    if (conf.firewall) { snprintf(text, sizeof(text), "TCP ports that are let in"); y = entry(x, y, w, "Exceptions", text, PORTS, "None", false); }
    if (edited) { const char* wrong = fault(); y += 16; int bw = ui_button_w("Apply", 0) + 24, uw = ui_button_w("Undo", 0); ui_button(UI_ID(APPLY, 0), x + w - bw, y, bw, 34, "Apply", 0, UI_PRIMARY | (wrong ? UI_OFF : 0)); ui_button(UI_ID(UNDO, 0), x + w - bw - 10 - uw, y, uw, 34, "Undo", 0, 0); if (wrong) { ui_glyph(G_WARN, x + 2, y + 9, 16, UI_ORANGE); ui_txt_fit(x + 26, y + 17, w - bw - uw - 50, wrong, 12, 0, UI_ORANGE); } y += 34; }
    return y;
}
static void click(int id, int x, int y) {
    (void)y; int i = UI_INDEX(id), was = focus; focus = -1;
    switch (UI_KIND(id)) {
    case FIELD: focus = i; if (was != i) app_redraw(); ui_edit_click(&fields[i], id, x); break;
    case DHCP: conf.dhcp = !conf.dhcp;
        if (!conf.dhcp && !fields[ADDRESS4].text[0]) for (int k = 0; k < link_count; k++) if (!strcmp(links[k].name, "eth0") && links[k].v4s) { ui_edit_set(&fields[ADDRESS4], links[k].v4[0]); ui_edit_set(&fields[ROUTER4], !strcmp(route_link, "eth0") ? router4 : ""); }   /* stay connected: start with the present address */
        apply_now(); break;
    case SLAAC: conf.slaac = !conf.slaac; apply_now(); break;
    case WALL: conf.firewall = !conf.firewall; apply_now(); break;
    case APPLY: apply_now(); break;
    case UNDO: fill(); break;
    }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
        /* The field enum follows the visible order. Skip hidden entries when
         * entering the form as well as when moving between its fields. */
        int step = sym == XKB_KEY_Tab ? 1 : FIELDS - 1;
        if (focus < 0) focus = step == 1 ? FIELDS - 1 : 0;
        do focus = (focus + step) % FIELDS;
        while ((conf.dhcp && focus <= ROUTER4) || (!conf.firewall && focus == PORTS));
        ui_edit_all(&fields[focus]); reveal_focus = true; return true;
    }
    if (focus < 0) return false;
    if (sym == XKB_KEY_Escape) { focus = -1; return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (edited) apply_now(); else focus = -1; return true; }
    char before[1024]; strcpy(before, fields[focus].text); bool used = ui_edit_key(&fields[focus], sym, mods, utf8); if (strcmp(before, fields[focus].text)) edited = true; return used;
}
static void enter(void) { load_settings(&conf); fill(); focus = -1; reveal_focus = false; refresh(); }
static bool tick(void) { if (now_ms() - refreshed_ms < 3000) return false; refresh(); return true; }
const struct settings_page settings_network = {"network", "Network", G_CABLE, 0x5AC8FA, "ethernet cable internet ip address dhcp dns router firewall ipv6 vpn", enter, NULL, draw, NULL, click, NULL, key, tick};
