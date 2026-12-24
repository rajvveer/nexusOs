/* Settings > Network (also the application `aurora-app network`), and the boot step that applies the saved settings
 * (`aurora-app network --apply`, started once by the desktop).
 *
 * Status: every interface (link state, MAC, IPv4 and IPv6 addresses with their kind), the default routes of both
 * families, the DNS servers in use (/etc/resolv.conf as the kernel generates it) and VPN interfaces (WireGuard, TUN).
 * Settings, saved in /etc/nexus/network.conf (key=value; where the session cannot write it, e.g. the FAT32 desktop
 * disk, in /home/nexus/.aurora/network.conf, which then overrides it) and applied at once and at every boot:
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
 * same rules. At boot, an /etc/nftables.conf of the user's own is loaded with /usr/sbin/nft when nft is installed
 * (Debian's nftables.service does that); otherwise firewall=1 builds the table. Changing settings needs the desktop
 * owner's network administration rights (netlink.c netlink_admin), which the session has.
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

#define CONF_PATH "/etc/nexus/network.conf"
#define USER_CONF "/home/nexus/.aurora/network.conf"
#define NFT_CONF "/etc/nftables.conf"
#define MARKER "# Managed by NexusOS Aurora Network settings"

struct settings { bool dhcp, firewall; char static4[64], dns[200], allow_tcp[100]; bool slaac; char static6[100]; };
static struct settings conf = {true, false, "", "", "22", true, ""};
static char message[200];
static uint64_t refreshed_ms;
void aurora_wifi_boot(void);

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

/* ---- settings file ---- */
static void load_file(struct settings* s, const char* path) {
    FILE* f = fopen(path, "r"); if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0; char* eq = strchr(line, '='); if (!eq || line[0] == '#') continue;
        *eq = 0; const char* v = eq + 1;
        if (!strcmp(line, "dhcp")) s->dhcp = atoi(v) != 0;
        else if (!strcmp(line, "firewall")) s->firewall = atoi(v) != 0;
        else if (!strcmp(line, "static4")) snprintf(s->static4, sizeof(s->static4), "%s", v);
        else if (!strcmp(line, "dns")) snprintf(s->dns, sizeof(s->dns), "%s", v);
        else if (!strcmp(line, "allow_tcp")) snprintf(s->allow_tcp, sizeof(s->allow_tcp), "%s", v);
        else if (!strcmp(line, "slaac")) s->slaac = atoi(v) != 0;
        else if (!strcmp(line, "static6")) snprintf(s->static6, sizeof(s->static6), "%s", v);
    }
    fclose(f);
}
/* The system file, then the desktop owner's (Aurora keeps its settings in /home/nexus/.aurora): on the FAT32 desktop
 * disk only the home folder is writable for the session, so settings saved from the app land there and win. */
static void load_settings(struct settings* s) { load_file(s, CONF_PATH); load_file(s, USER_CONF); }
static int save_file(const struct settings* s, const char* path) {
    char temporary[96]; snprintf(temporary, sizeof(temporary), "%s.new", path);
    FILE* f = fopen(temporary, "w"); if (!f) return -errno;
    fprintf(f, "%s\ndhcp=%d\nstatic4=%s\ndns=%s\nfirewall=%d\nallow_tcp=%s\nslaac=%d\nstatic6=%s\n", MARKER, s->dhcp, s->static4, s->dns,
            s->firewall, s->allow_tcp, s->slaac, s->static6);
    bool good = fflush(f) == 0 && fsync(fileno(f)) == 0; int e = good ? 0 : -errno; good = fclose(f) == 0 && good;
    if (!good || rename(temporary, path)) { if (!e) e = -errno; unlink(temporary); return e ? e : -EIO; }
    return 0;
}
static bool save_settings(const struct settings* s) {
    mkdir("/etc", 0755); mkdir("/etc/nexus", 0755);
    int e = save_file(s, CONF_PATH);
    if (!e) { unlink(USER_CONF); return true; }   /* the system file holds everything again */
    if (e == -EROFS || e == -EACCES || e == -EPERM) {
        mkdir("/home/nexus/.aurora", 0755);
        if (!(e = save_file(s, USER_CONF))) return true;
    }
    snprintf(message, sizeof(message), "Saving settings failed: %s", strerror(-e)); return false;
}
static int write_text(const char* path, const char* text) {
    int fd = open(path, O_WRONLY); if (fd < 0) return -errno;
    ssize_t n = write(fd, text, strlen(text)); int e = n < 0 ? -errno : 0; close(fd); return e;
}

/* ---- rtnetlink helpers ---- */
struct request { struct nlmsghdr h; union { struct ifaddrmsg a; struct rtmsg r; } u; char attrs[256]; };
static void add_attr(struct nlmsghdr* h, unsigned max, unsigned short type, const void* data, unsigned length) {
    struct rtattr* r = (void*)((char*)h + NLMSG_ALIGN(h->nlmsg_len));
    if (NLMSG_ALIGN(h->nlmsg_len) + RTA_SPACE(length) > max) return;
    r->rta_type = type; r->rta_len = (unsigned short)RTA_LENGTH(length); memcpy(RTA_DATA(r), data, length);
    h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + RTA_SPACE(length);
}
static int talk(int protocol, void* message_data, unsigned length) {
    /* send, then collect every reply until the kernel goes quiet: the first negative NLMSG_ERROR is the result */
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, protocol); if (fd < 0) return -errno;
    if (send(fd, message_data, length, 0) < 0) { int e = -errno; close(fd); return e; }
    int result = 0, wait = 2000; char buffer[8192];
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, wait) <= 0) break;
        ssize_t n = recv(fd, buffer, sizeof(buffer), 0); if (n <= 0) break;
        for (struct nlmsghdr* h = (void*)buffer; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n))
            if (h->nlmsg_type == NLMSG_ERROR) { int e = ((struct nlmsgerr*)NLMSG_DATA(h))->error; if (e && !result) result = e; }
        wait = 150;
    }
    close(fd); return result;
}
static int set_static4(const char* spec) {
    char text[64]; snprintf(text, sizeof(text), "%s", spec);
    char* gw = strchr(text, ' '); if (gw) *gw++ = 0;
    char* slash = strchr(text, '/'); int plen = 24; if (slash) { *slash = 0; plen = atoi(slash + 1); }
    struct in_addr address, gateway; if (inet_pton(AF_INET, text, &address) != 1 || plen < 1 || plen > 32) return -EINVAL;
    unsigned index = if_nametoindex("eth0"); if (!index) return -ENODEV;
    struct request q; memset(&q, 0, sizeof(q));
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)); q.h.nlmsg_type = RTM_NEWADDR; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE; q.h.nlmsg_seq = 1;
    q.u.a.ifa_family = AF_INET; q.u.a.ifa_prefixlen = (unsigned char)plen; q.u.a.ifa_index = index;
    add_attr(&q.h, sizeof(q), IFA_LOCAL, &address, 4); add_attr(&q.h, sizeof(q), IFA_ADDRESS, &address, 4);
    int e = talk(NETLINK_ROUTE, &q, q.h.nlmsg_len); if (e && e != -EEXIST) return e;
    if (gw && *gw) {
        if (inet_pton(AF_INET, gw, &gateway) != 1) return -EINVAL;
        memset(&q, 0, sizeof(q));
        q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg)); q.h.nlmsg_type = RTM_NEWROUTE; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE; q.h.nlmsg_seq = 2;
        q.u.r.rtm_family = AF_INET; q.u.r.rtm_table = RT_TABLE_MAIN; q.u.r.rtm_protocol = RTPROT_STATIC; q.u.r.rtm_scope = RT_SCOPE_UNIVERSE; q.u.r.rtm_type = RTN_UNICAST;
        add_attr(&q.h, sizeof(q), RTA_GATEWAY, &gateway, 4); add_attr(&q.h, sizeof(q), RTA_OIF, &index, 4);
        e = talk(NETLINK_ROUTE, &q, q.h.nlmsg_len); if (e && e != -EEXIST) return e;
    }
    return 0;
}
static void remove_static4(const char* spec) {   /* a replaced static IPv4 setting: its address (and so its routes) goes */
    char text[64]; snprintf(text, sizeof(text), "%s", spec);
    char* gw = strchr(text, ' '); if (gw) *gw = 0;
    char* slash = strchr(text, '/'); int plen = 24; if (slash) { *slash = 0; plen = atoi(slash + 1); }
    struct in_addr address; unsigned index = if_nametoindex("eth0");
    if (inet_pton(AF_INET, text, &address) != 1 || plen < 1 || plen > 32 || !index) return;
    struct request q; memset(&q, 0, sizeof(q));
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)); q.h.nlmsg_type = RTM_DELADDR; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK; q.h.nlmsg_seq = 6;
    q.u.a.ifa_family = AF_INET; q.u.a.ifa_prefixlen = (unsigned char)plen; q.u.a.ifa_index = index;
    add_attr(&q.h, sizeof(q), IFA_LOCAL, &address, 4);
    talk(NETLINK_ROUTE, &q, q.h.nlmsg_len);
}

/* ---- IPv6: automatic (router advertisements: SLAAC, default router, RDNSS) and/or one static address ----
 * static6 = "ADDRESS[/PREFIX] [GATEWAY]" (prefix 64 by default; a link-local gateway is fine: eth0 is the device). */
static int parse_static6(const char* spec, struct in6_addr* address, int* plen, struct in6_addr* gateway, bool* has_gateway) {
    char text[100]; snprintf(text, sizeof(text), "%s", spec);
    char* gw = strchr(text, ' '); if (gw) { *gw++ = 0; while (*gw == ' ') gw++; }
    char* slash = strchr(text, '/'); *plen = 64;
    if (slash) { *slash = 0; char* end; long n = strtol(slash + 1, &end, 10); if (*end || n < 1 || n > 128) return -EINVAL; *plen = (int)n; }
    if (inet_pton(AF_INET6, text, address) != 1 || IN6_IS_ADDR_MULTICAST(address) || IN6_IS_ADDR_UNSPECIFIED(address) ||
        IN6_IS_ADDR_LOOPBACK(address) || IN6_IS_ADDR_V4MAPPED(address) || IN6_IS_ADDR_LINKLOCAL(address)) return -EINVAL;
    *has_gateway = gw && *gw;
    if (*has_gateway && (inet_pton(AF_INET6, gw, gateway) != 1 || IN6_IS_ADDR_MULTICAST(gateway) || IN6_IS_ADDR_UNSPECIFIED(gateway))) return -EINVAL;
    return 0;
}
static int address6(bool add, unsigned index, const struct in6_addr* a, int plen) {
    struct request q; memset(&q, 0, sizeof(q));
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)); q.h.nlmsg_type = add ? RTM_NEWADDR : RTM_DELADDR;
    q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_REPLACE : 0); q.h.nlmsg_seq = 3;
    q.u.a.ifa_family = AF_INET6; q.u.a.ifa_prefixlen = (unsigned char)plen; q.u.a.ifa_index = index;
    add_attr(&q.h, sizeof(q), IFA_LOCAL, a, 16); add_attr(&q.h, sizeof(q), IFA_ADDRESS, a, 16);
    return talk(NETLINK_ROUTE, &q, q.h.nlmsg_len);
}
static int default6(bool add, unsigned index, const struct in6_addr* gateway, unsigned char protocol) {
    struct request q; memset(&q, 0, sizeof(q));
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg)); q.h.nlmsg_type = add ? RTM_NEWROUTE : RTM_DELROUTE;
    q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_REPLACE : 0); q.h.nlmsg_seq = 4;
    q.u.r.rtm_family = AF_INET6; q.u.r.rtm_table = RT_TABLE_MAIN; q.u.r.rtm_protocol = protocol;
    q.u.r.rtm_scope = RT_SCOPE_UNIVERSE; q.u.r.rtm_type = RTN_UNICAST;
    if (gateway) add_attr(&q.h, sizeof(q), RTA_GATEWAY, gateway, 16);
    add_attr(&q.h, sizeof(q), RTA_OIF, &index, 4);
    return talk(NETLINK_ROUTE, &q, q.h.nlmsg_len);
}
/* Manual IPv6: the addresses router advertisements configured on eth0 (global, not permanent) are removed */
static void flush_autoconf6(unsigned index) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE); if (fd < 0) return;
    struct { struct nlmsghdr h; struct ifaddrmsg m; } q = {{sizeof(q), RTM_GETADDR, NLM_F_REQUEST | NLM_F_DUMP, 5, 0}, {AF_INET6, 0, 0, 0, 0}};
    struct { struct in6_addr a; int plen; } victims[16]; int count = 0;
    if (send(fd, &q, sizeof(q), 0) == (ssize_t)sizeof(q)) {
        static char buffer[16384]; bool done = false;
        while (!done) {
            struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 2000) <= 0) break;
            ssize_t n = recv(fd, buffer, sizeof(buffer), 0); if (n <= 0) break;
            for (struct nlmsghdr* h = (void*)buffer; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
                if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = true; break; }
                if (h->nlmsg_type != RTM_NEWADDR) continue;
                struct ifaddrmsg* m = NLMSG_DATA(h); uint32_t flags = m->ifa_flags; struct in6_addr a; bool have = false;
                int length = (int)IFA_PAYLOAD(h);
                for (struct rtattr* r = IFA_RTA(m); RTA_OK(r, length); r = RTA_NEXT(r, length)) {
                    if (r->rta_type == IFA_ADDRESS && RTA_PAYLOAD(r) == 16) { memcpy(&a, RTA_DATA(r), 16); have = true; }
                    if (r->rta_type == IFA_FLAGS && RTA_PAYLOAD(r) == 4) memcpy(&flags, RTA_DATA(r), 4);
                }
                if (have && m->ifa_index == index && m->ifa_scope == RT_SCOPE_UNIVERSE && !(flags & IFA_F_PERMANENT) && count < 16)
                    { victims[count].a = a; victims[count].plen = m->ifa_prefixlen; count++; }
            }
        }
    }
    close(fd);
    for (int i = 0; i < count; i++) address6(false, index, &victims[i].a, victims[i].plen);
    for (int i = 0; i < 8 && default6(false, index, NULL, RTPROT_RA) == 0; i++) {}
}
static int apply_ipv6(const struct settings* s, const struct settings* old) {
    unsigned index = if_nametoindex("eth0"); if (!index) return s->static6[0] || !s->slaac ? -ENODEV : 0;
    const char* value = s->slaac ? "1\n" : "0\n";
    int e = write_text("/proc/sys/net/ipv6/conf/eth0/accept_ra", value); if (e < 0) return e;
    if ((e = write_text("/proc/sys/net/ipv6/conf/eth0/autoconf", value)) < 0) return e;
    if (!s->slaac) flush_autoconf6(index);
    struct in6_addr address, gateway, old_address, old_gateway; int plen = 64, old_plen = 64; bool has_gateway = false, old_has_gateway = false;
    if (s->static6[0] && (e = parse_static6(s->static6, &address, &plen, &gateway, &has_gateway)) < 0) return e;
    if (old && old->static6[0] && strcmp(old->static6, s->static6) &&
        !parse_static6(old->static6, &old_address, &old_plen, &old_gateway, &old_has_gateway)) {   /* the replaced setting goes */
        if (old_has_gateway) default6(false, index, &old_gateway, RTPROT_STATIC);
        if (!s->static6[0] || memcmp(&old_address, &address, 16)) address6(false, index, &old_address, old_plen);
    }
    if (!s->static6[0]) return 0;
    if ((e = address6(true, index, &address, plen)) < 0 && e != -EEXIST) return e;
    if (has_gateway && (e = default6(true, index, &gateway, RTPROT_STATIC)) < 0 && e != -EEXIST) return e;
    return 0;
}

/* ---- nf_tables over nfnetlink: the "inet nexus" table ---- */
#define NFT_BUF 16384
struct nbuf { uint8_t data[NFT_BUF]; unsigned used, nest[8], depth; uint32_t seq; };
static void put(struct nbuf* b, const void* d, unsigned n) { if (b->used + ((n + 3) & ~3U) > NFT_BUF) return; memcpy(b->data + b->used, d, n); memset(b->data + b->used + n, 0, ((n + 3) & ~3U) - n); b->used += (n + 3) & ~3U; }
static unsigned msg_begin(struct nbuf* b, uint16_t type, uint16_t flags, uint8_t family, uint16_t res) {
    unsigned at = b->used; struct nlmsghdr h = {0, type, (uint16_t)(NLM_F_REQUEST | flags), ++b->seq, 0}; put(b, &h, sizeof(h));
    uint8_t g[4] = {family, 0, (uint8_t)(res >> 8), (uint8_t)res}; put(b, g, 4); return at;
}
static void msg_end(struct nbuf* b, unsigned at) { uint32_t length = b->used - at; memcpy(b->data + at, &length, 4); }
static void attr(struct nbuf* b, uint16_t type, const void* d, unsigned n) { uint16_t h[2] = {(uint16_t)(4 + n), type}; put(b, h, 4); if (n) put(b, d, n); }
static void attr_str(struct nbuf* b, uint16_t type, const char* s) { attr(b, type, s, (unsigned)strlen(s) + 1); }
static void attr_be32(struct nbuf* b, uint16_t type, uint32_t v) { v = htonl(v); attr(b, type, &v, 4); }
static void nest(struct nbuf* b, uint16_t type) { b->nest[b->depth++] = b->used; uint16_t h[2] = {4, (uint16_t)(type | 0x8000)}; put(b, h, 4); }
static void unnest(struct nbuf* b) { unsigned at = b->nest[--b->depth]; uint16_t n = (uint16_t)(b->used - at); memcpy(b->data + at, &n, 2); }
/* expressions */
static void expr_begin(struct nbuf* b, const char* name) { nest(b, 1 /* LIST_ELEM */); attr_str(b, 1, name); nest(b, 2 /* EXPR_DATA */); }
static void expr_end(struct nbuf* b) { unnest(b); unnest(b); }
static void value(struct nbuf* b, uint16_t type, const void* d, unsigned n) { nest(b, type); attr(b, 1 /* DATA_VALUE */, d, n); unnest(b); }
static void e_meta(struct nbuf* b, uint32_t key) { expr_begin(b, "meta"); attr_be32(b, 1, 1); attr_be32(b, 2, key); expr_end(b); }   /* DREG 1, KEY */
static void e_ct_state(struct nbuf* b) { expr_begin(b, "ct"); attr_be32(b, 1, 1); attr_be32(b, 2, 0); expr_end(b); }
static void e_bitwise(struct nbuf* b, uint32_t mask) { uint32_t zero = 0; expr_begin(b, "bitwise"); attr_be32(b, 1, 1); attr_be32(b, 2, 1); attr_be32(b, 3, 4); value(b, 4, &mask, 4); value(b, 5, &zero, 4); expr_end(b); }
static void e_cmp(struct nbuf* b, uint32_t op, const void* d, unsigned n) { expr_begin(b, "cmp"); attr_be32(b, 1, 1); attr_be32(b, 2, op); value(b, 3, d, n); expr_end(b); }
static void e_payload(struct nbuf* b, uint32_t base, uint32_t offset, uint32_t length) { expr_begin(b, "payload"); attr_be32(b, 1, 1); attr_be32(b, 2, base); attr_be32(b, 3, offset); attr_be32(b, 4, length); expr_end(b); }
static void e_verdict(struct nbuf* b, int32_t code) {
    expr_begin(b, "immediate"); attr_be32(b, 1, 0); nest(b, 2); nest(b, 2 /* DATA_VERDICT */); attr_be32(b, 1, (uint32_t)code); unnest(b); unnest(b); expr_end(b);
}
static void e_counter(struct nbuf* b) { uint64_t zero = 0; expr_begin(b, "counter"); attr(b, 1, &zero, 8); attr(b, 2, &zero, 8); expr_end(b); }
static unsigned rule_begin(struct nbuf* b) { unsigned at = msg_begin(b, (10 << 8) | 6, NLM_F_CREATE | NLM_F_APPEND | NLM_F_ACK, 1, 0); attr_str(b, 1, "nexus"); attr_str(b, 2, "input"); nest(b, 4); return at; }
static void rule_end(struct nbuf* b, unsigned at) { unnest(b); msg_end(b, at); }
static int run_batch(struct nbuf* b) {
    unsigned at = msg_begin(b, 17 /* BATCH_END */, 0, 0, 10); msg_end(b, at);
    return talk(NETLINK_NETFILTER, b->data, b->used);
}
static void batch_begin(struct nbuf* b) { b->used = 0; b->depth = 0; b->seq = (uint32_t)time(NULL); unsigned at = msg_begin(b, 16 /* BATCH_BEGIN */, 0, 0, 10); msg_end(b, at); }
static int firewall_off(void) {
    static struct nbuf b; batch_begin(&b);
    unsigned at = msg_begin(&b, (10 << 8) | 2 /* DELTABLE */, NLM_F_ACK, 1, 0); attr_str(&b, 1, "nexus"); msg_end(&b, at);
    int e = run_batch(&b); return e == -ENOENT ? 0 : e;
}
static int firewall_on(const char* allow_tcp) {
    firewall_off();
    static struct nbuf b; batch_begin(&b);
    unsigned at = msg_begin(&b, (10 << 8) | 0 /* NEWTABLE */, NLM_F_CREATE | NLM_F_ACK, 1, 0); attr_str(&b, 1, "nexus"); msg_end(&b, at);
    at = msg_begin(&b, (10 << 8) | 3 /* NEWCHAIN */, NLM_F_CREATE | NLM_F_ACK, 1, 0);
    attr_str(&b, 1, "nexus"); attr_str(&b, 3, "input");
    nest(&b, 4); attr_be32(&b, 1, 1 /* NF_INET_LOCAL_IN */); attr_be32(&b, 2, 0); unnest(&b);
    attr_be32(&b, 5, 0 /* NF_DROP */); attr_str(&b, 7, "filter"); msg_end(&b, at);
    uint32_t zero = 0; uint8_t icmp6 = 58, tcp = 6, udp = 17; uint32_t lo = if_nametoindex("lo");
    at = rule_begin(&b); e_ct_state(&b); e_bitwise(&b, 1u /* invalid */); e_cmp(&b, 1 /* NEQ */, &zero, 4); e_verdict(&b, 0 /* drop */); rule_end(&b, at);
    at = rule_begin(&b); e_ct_state(&b); e_bitwise(&b, 2u | 4u /* established, related */); e_cmp(&b, 1, &zero, 4); e_verdict(&b, 1 /* accept */); rule_end(&b, at);
    at = rule_begin(&b); e_meta(&b, 4 /* IIF */); e_cmp(&b, 0, &lo, 4); e_verdict(&b, 1); rule_end(&b, at);
    at = rule_begin(&b); e_meta(&b, 16 /* L4PROTO */); e_cmp(&b, 0, &icmp6, 1); e_verdict(&b, 1); rule_end(&b, at);
    uint16_t dhcp6 = htons(546);
    at = rule_begin(&b); e_meta(&b, 16); e_cmp(&b, 0, &udp, 1); e_payload(&b, 2, 2, 2); e_cmp(&b, 0, &dhcp6, 2); e_verdict(&b, 1); rule_end(&b, at);
    char list[100]; snprintf(list, sizeof(list), "%s", allow_tcp);
    for (char* save = NULL, *t = strtok_r(list, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) {
        long port = strtol(t, NULL, 10); if (port <= 0 || port > 65535) continue;
        uint16_t p = htons((uint16_t)port);
        at = rule_begin(&b); e_meta(&b, 16); e_cmp(&b, 0, &tcp, 1); e_payload(&b, 2, 2, 2); e_cmp(&b, 0, &p, 2); e_verdict(&b, 1); rule_end(&b, at);
    }
    at = rule_begin(&b); e_counter(&b); rule_end(&b, at);   /* what the policy drops */
    return run_batch(&b);
}
static void write_nftables_conf(const struct settings* s) {
    FILE* f = fopen(NFT_CONF, "r");
    if (f) { char head[128] = ""; if (!fgets(head, sizeof(head), f)) head[0] = 0; if (!fgets(head, sizeof(head), f)) head[0] = 0; fclose(f); if (!strstr(head, "NexusOS")) return; }   /* the user's own file */
    f = fopen(NFT_CONF, "w"); if (!f) return;
    fprintf(f, "#!/usr/sbin/nft -f\n%s\n", MARKER);
    if (!s->firewall) { fprintf(f, "# firewall off\n"); fclose(f); return; }
    fprintf(f, "table inet nexus {\n  chain input {\n    type filter hook input priority 0; policy drop;\n"
               "    ct state invalid drop\n    ct state established,related accept\n    iif \"lo\" accept\n"
               "    meta l4proto ipv6-icmp accept\n    udp dport 546 accept\n");
    char list[100]; snprintf(list, sizeof(list), "%s", s->allow_tcp);
    for (char* save = NULL, *t = strtok_r(list, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) { long port = strtol(t, NULL, 10); if (port > 0 && port <= 65535) fprintf(f, "    tcp dport %ld accept\n", port); }
    fprintf(f, "    counter\n  }\n}\n"); fclose(f);
}
static bool user_nftables_conf(void) {
    FILE* f = fopen(NFT_CONF, "r"); if (!f) return false;
    char head[128] = "", second[128] = ""; if (!fgets(head, sizeof(head), f)) head[0] = 0; if (!fgets(second, sizeof(second), f)) second[0] = 0; fclose(f);
    return !strstr(second, "NexusOS") && !strstr(head, "NexusOS");
}
static int run_nft_file(void) {
    if (access("/usr/sbin/nft", X_OK)) return -ENOENT;
    pid_t child = fork(); if (child < 0) return -errno;
    if (!child) { int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 1); dup2(null, 2); } execl("/usr/sbin/nft", "nft", "-f", NFT_CONF, (char*)NULL); _exit(127); }
    int status = 0; waitpid(child, &status, 0); return WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : -EIO;
}

/* ---- apply ---- */
static int apply(const struct settings* s, bool boot, const struct settings* old) {
    int errors = 0, e;
    if ((e = write_text("/proc/sys/net/nexus/dhcp", s->dhcp ? "1" : "0")) < 0) { errors++; snprintf(message, sizeof(message), "DHCP: %s", strerror(-e)); }
    if (!s->dhcp && s->static4[0] && (e = set_static4(s->static4)) < 0) { errors++; snprintf(message, sizeof(message), "Static IPv4 %s: %s", s->static4, strerror(-e)); }
    if (old && !old->dhcp && old->static4[0] && (s->dhcp || strcmp(old->static4, s->static4))) remove_static4(old->static4);
    if ((e = apply_ipv6(s, old)) < 0) { errors++; snprintf(message, sizeof(message), "IPv6 %s: %s", s->static6[0] ? s->static6 : "automatic", strerror(-e)); }
    if ((e = write_text("/proc/sys/net/nexus/dns", s->dns[0] ? s->dns : "\n")) < 0) { errors++; snprintf(message, sizeof(message), "DNS: %s", strerror(-e)); }
    if (boot && user_nftables_conf() && !access("/usr/sbin/nft", X_OK)) {
        if ((e = run_nft_file()) < 0) { errors++; snprintf(message, sizeof(message), "%s: nft failed", NFT_CONF); }
    } else if (s->firewall) {
        if ((e = firewall_on(s->allow_tcp)) < 0) { errors++; snprintf(message, sizeof(message), "Firewall: %s", strerror(-e)); }
    } else if (!boot) firewall_off();
    if (!boot) write_nftables_conf(s);
    if (!errors) snprintf(message, sizeof(message), "Network settings applied");
    return errors;
}
int aurora_network_apply(void) {
    struct settings s = conf; load_settings(&s);
    int errors = apply(&s, true, NULL);
    aurora_wifi_boot();                          /* saved Wi-Fi networks reconnect */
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
static struct ui_edit fields[FIELDS]; static int focus = -1; static bool edited;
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
    struct settings next = conf; bool fits = join(next.static4, sizeof(next.static4), &fields[ADDRESS4], &fields[ROUTER4]) && join(next.static6, sizeof(next.static6), &fields[ADDRESS6], &fields[ROUTER6]) &&
        (size_t)snprintf(next.dns, sizeof(next.dns), "%s", fields[DNS].text) < sizeof(next.dns) && (size_t)snprintf(next.allow_tcp, sizeof(next.allow_tcp), "%s", fields[PORTS].text) < sizeof(next.allow_tcp);
    if (!fits) { settings_message("One of the fields is too long."); return; }
    message[0] = 0; struct settings old = {true, false, "", "", "22", true, ""}; load_settings(&old);   /* what is replaced */
    conf = next; if (save_settings(&conf)) apply(&conf, false, &old);
    printf("[64] NETWORK SETTINGS SAVED dhcp=%d static4=%s slaac=%d static6=%s dns=%s firewall=%d allow_tcp=%s %s\n", conf.dhcp, conf.static4, conf.slaac, conf.static6, conf.dns, conf.firewall, conf.allow_tcp, message); fflush(stdout);
    settings_message(message); fill(); focus = -1; refresh();
}
static int entry(int x, int y, int w, const char* label, const char* detail, int field, const char* hint, bool dim) {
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
    y = set_head(x, y + SET_GAP, w, "Names and safety", NULL); ui_card(x, y, w, (conf.firewall ? 3 : 2) * SET_ROW); int fw = w > 520 ? 290 : 230; set_row(x, y, w, SET_ROW, "DNS servers", "They turn names into addresses", fw); ui_entry(UI_ID(FIELD, DNS), x + w - 12 - fw, y + 9, fw, 32, &fields[DNS], focus == DNS, "Automatic", 0, 0); y += SET_ROW;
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
    static const int order[FIELDS] = {ADDRESS4, ROUTER4, ADDRESS6, ROUTER6, DNS, PORTS}; if (focus < 0) return false;
    if (sym == XKB_KEY_Escape) { focus = -1; return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (edited) apply_now(); else focus = -1; return true; }
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) { int step = sym == XKB_KEY_Tab ? 1 : FIELDS - 1, at = 0; while (order[at] != focus) at++; do at = (at + step) % FIELDS; while ((conf.dhcp && order[at] <= ROUTER4) || (!conf.firewall && order[at] == PORTS)); focus = order[at]; ui_edit_all(&fields[focus]); return true; }
    char before[1024]; strcpy(before, fields[focus].text); bool used = ui_edit_key(&fields[focus], sym, mods, utf8); if (strcmp(before, fields[focus].text)) edited = true; return used;
}
static void enter(void) { load_settings(&conf); fill(); focus = -1; refresh(); }
static bool tick(void) { if (now_ms() - refreshed_ms < 3000) return false; refresh(); return true; }
const struct settings_page settings_network = {"network", "Network", G_CABLE, 0x5AC8FA, "ethernet cable internet ip address dhcp dns router firewall ipv6 vpn", enter, NULL, draw, NULL, click, NULL, key, tick};
