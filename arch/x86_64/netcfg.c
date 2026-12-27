/* Network settings engine (netcfg.h): file, validation, apply (rtnetlink, nf_tables over nfnetlink, sysctls) and the
 * nexus-netd client. Compiled into nexus-netd (root) and, through aurora_network.c, into aurora-app. */
#define _GNU_SOURCE
#include "netcfg.h"
#include "privileged.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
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

#define NFT_CONF "/etc/nftables.conf"

/* ---- settings ---- */
void netcfg_defaults(struct netcfg* s) { memset(s, 0, sizeof(*s)); s->dhcp = true; s->slaac = true; snprintf(s->allow_tcp, sizeof(s->allow_tcp), "22"); }
static bool copy_value(char* out, size_t size, const char* value) {
    size_t n = strlen(value); if (n >= size) return false;
    for (size_t i = 0; i < n; i++) if ((unsigned char)value[i] < 0x20 || (unsigned char)value[i] > 0x7E) return false;
    memcpy(out, value, n + 1); return true;
}
static bool flag(const char* value, bool* out) { if (!strcmp(value, "0") || !strcmp(value, "1")) { *out = value[0] == '1'; return true; } return false; }
bool netcfg_set(struct netcfg* s, const char* key, const char* value) {
    if (!strcmp(key, "dhcp")) return flag(value, &s->dhcp);
    if (!strcmp(key, "firewall")) return flag(value, &s->firewall);
    if (!strcmp(key, "slaac")) return flag(value, &s->slaac);
    if (!strcmp(key, "static4")) return copy_value(s->static4, sizeof(s->static4), value);
    if (!strcmp(key, "static6")) return copy_value(s->static6, sizeof(s->static6), value);
    if (!strcmp(key, "dns")) return copy_value(s->dns, sizeof(s->dns), value);
    if (!strcmp(key, "allow_tcp")) return copy_value(s->allow_tcp, sizeof(s->allow_tcp), value);
    return false;
}
bool netcfg_load_file(struct netcfg* s, const char* path) {
    FILE* f = fopen(path, "re"); if (!f) return false;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0; char* eq = strchr(line, '='); if (!eq || line[0] == '#') continue;
        *eq = 0; struct netcfg before = *s;
        if (!netcfg_set(s, line, eq + 1)) *s = before;   /* a damaged value keeps the previous one */
    }
    fclose(f); return true;
}
int netcfg_format(const struct netcfg* s, char* out, size_t size) {
    return snprintf(out, size, "%s\ndhcp=%d\nstatic4=%s\ndns=%s\nfirewall=%d\nallow_tcp=%s\nslaac=%d\nstatic6=%s\n", NETCFG_MARKER, s->dhcp, s->static4,
                    s->dns, s->firewall, s->allow_tcp, s->slaac, s->static6);
}
int netcfg_save(const struct netcfg* s, const char* path) {
    char temporary[128], text[700]; snprintf(temporary, sizeof(temporary), "%s.new", path);
    int n = netcfg_format(s, text, sizeof(text)); if (n < 0 || n >= (int)sizeof(text)) return -EINVAL;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644); if (fd < 0) return -errno;
    bool good = write(fd, text, (size_t)n) == n && fsync(fd) == 0; int e = good ? 0 : -errno; good = close(fd) == 0 && good;
    if (!good || rename(temporary, path)) { if (!e) e = -errno; unlink(temporary); return e ? e : -EIO; }
    return 0;
}

/* ---- validation (nexus-netd refuses anything else) ---- */
static int parse_static4(const char* spec, struct in_addr* address, int* plen, struct in_addr* gateway, bool* has_gateway) {
    char text[64]; if (snprintf(text, sizeof(text), "%s", spec) >= (int)sizeof(text)) return -EINVAL;
    char* gw = strchr(text, ' '); if (gw) { *gw++ = 0; while (*gw == ' ') gw++; }
    char* slash = strchr(text, '/'); *plen = 24;
    if (slash) { *slash = 0; char* end; long n = strtol(slash + 1, &end, 10); if (*end || end == slash + 1 || n < 1 || n > 32) return -EINVAL; *plen = (int)n; }
    if (inet_pton(AF_INET, text, address) != 1) return -EINVAL;
    uint32_t a = ntohl(address->s_addr);
    if (!a || (a >> 24) == 127 || (a >> 28) == 14 || a == 0xFFFFFFFFU) return -EINVAL;   /* unspecified, loopback, multicast, broadcast */
    *has_gateway = gw && *gw;
    if (*has_gateway && (inet_pton(AF_INET, gw, gateway) != 1 || !gateway->s_addr || (ntohl(gateway->s_addr) >> 28) == 14)) return -EINVAL;
    return 0;
}
static int parse_static6(const char* spec, struct in6_addr* address, int* plen, struct in6_addr* gateway, bool* has_gateway) {
    char text[100]; if (snprintf(text, sizeof(text), "%s", spec) >= (int)sizeof(text)) return -EINVAL;
    char* gw = strchr(text, ' '); if (gw) { *gw++ = 0; while (*gw == ' ') gw++; }
    char* slash = strchr(text, '/'); *plen = 64;
    if (slash) { *slash = 0; char* end; long n = strtol(slash + 1, &end, 10); if (*end || end == slash + 1 || n < 1 || n > 128) return -EINVAL; *plen = (int)n; }
    if (inet_pton(AF_INET6, text, address) != 1 || IN6_IS_ADDR_MULTICAST(address) || IN6_IS_ADDR_UNSPECIFIED(address) ||
        IN6_IS_ADDR_LOOPBACK(address) || IN6_IS_ADDR_V4MAPPED(address) || IN6_IS_ADDR_LINKLOCAL(address)) return -EINVAL;
    *has_gateway = gw && *gw;
    if (*has_gateway && (inet_pton(AF_INET6, gw, gateway) != 1 || IN6_IS_ADDR_MULTICAST(gateway) || IN6_IS_ADDR_UNSPECIFIED(gateway))) return -EINVAL;
    return 0;
}
static bool domain_ok(const char* d) {
    size_t n = strlen(d); if (!n || n > 63) return false;
    for (const char* p = d; *p; p++) if (!(isalnum((unsigned char)*p) || *p == '-' || *p == '.')) return false;
    return d[0] != '.' && d[0] != '-';
}
int netcfg_validate(const struct netcfg* s, char* why, size_t size) {
    struct in_addr a4, g4; struct in6_addr a6, g6; int plen; bool gw;
    if (s->static4[0] && parse_static4(s->static4, &a4, &plen, &g4, &gw)) { snprintf(why, size, "static4"); return -EINVAL; }
    if (s->static6[0] && parse_static6(s->static6, &a6, &plen, &g6, &gw)) { snprintf(why, size, "static6"); return -EINVAL; }
    char list[200]; snprintf(list, sizeof(list), "%s", s->dns); unsigned servers = 0;
    for (char* save = NULL, *t = strtok_r(list, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) {
        if (!strncmp(t, "search=", 7)) { if (!domain_ok(t + 7)) { snprintf(why, size, "dns search"); return -EINVAL; } continue; }
        if (inet_pton(AF_INET, t, &a4) != 1 && inet_pton(AF_INET6, t, &a6) != 1) { snprintf(why, size, "dns server"); return -EINVAL; }
        if (++servers > 6) { snprintf(why, size, "dns: too many servers"); return -EINVAL; }
    }
    snprintf(list, sizeof(list), "%s", s->allow_tcp); unsigned ports = 0;
    for (char* save = NULL, *t = strtok_r(list, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) {
        char* end; long port = strtol(t, &end, 10);
        if (*end || port < 1 || port > 65535 || ++ports > 32) { snprintf(why, size, "allow_tcp"); return -EINVAL; }
    }
    return 0;
}

/* ---- apply: rtnetlink ---- */
static int write_text(const char* path, const char* text) {
    int fd = open(path, O_WRONLY | O_CLOEXEC); if (fd < 0) return -errno;
    ssize_t n = write(fd, text, strlen(text)); int e = n < 0 ? -errno : 0; close(fd); return e;
}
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
    struct in_addr address, gateway; int plen; bool has_gateway;
    if (parse_static4(spec, &address, &plen, &gateway, &has_gateway)) return -EINVAL;
    unsigned index = if_nametoindex("eth0"); if (!index) return -ENODEV;
    struct request q; memset(&q, 0, sizeof(q));
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)); q.h.nlmsg_type = RTM_NEWADDR; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE; q.h.nlmsg_seq = 1;
    q.u.a.ifa_family = AF_INET; q.u.a.ifa_prefixlen = (unsigned char)plen; q.u.a.ifa_index = index;
    add_attr(&q.h, sizeof(q), IFA_LOCAL, &address, 4); add_attr(&q.h, sizeof(q), IFA_ADDRESS, &address, 4);
    int e = talk(NETLINK_ROUTE, &q, q.h.nlmsg_len); if (e && e != -EEXIST) return e;
    if (has_gateway) {
        memset(&q, 0, sizeof(q));
        q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg)); q.h.nlmsg_type = RTM_NEWROUTE; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE; q.h.nlmsg_seq = 2;
        q.u.r.rtm_family = AF_INET; q.u.r.rtm_table = RT_TABLE_MAIN; q.u.r.rtm_protocol = RTPROT_STATIC; q.u.r.rtm_scope = RT_SCOPE_UNIVERSE; q.u.r.rtm_type = RTN_UNICAST;
        add_attr(&q.h, sizeof(q), RTA_GATEWAY, &gateway, 4); add_attr(&q.h, sizeof(q), RTA_OIF, &index, 4);
        e = talk(NETLINK_ROUTE, &q, q.h.nlmsg_len); if (e && e != -EEXIST) return e;
    }
    return 0;
}
static void remove_static4(const char* spec) {   /* a replaced static IPv4 setting: its address (and so its routes) goes */
    struct in_addr address, gateway; int plen; bool has_gateway; unsigned index = if_nametoindex("eth0");
    if (parse_static4(spec, &address, &plen, &gateway, &has_gateway) || !index) return;
    struct request q; memset(&q, 0, sizeof(q));
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)); q.h.nlmsg_type = RTM_DELADDR; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK; q.h.nlmsg_seq = 6;
    q.u.a.ifa_family = AF_INET; q.u.a.ifa_prefixlen = (unsigned char)plen; q.u.a.ifa_index = index;
    add_attr(&q.h, sizeof(q), IFA_LOCAL, &address, 4);
    talk(NETLINK_ROUTE, &q, q.h.nlmsg_len);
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
static int apply_ipv6(const struct netcfg* s, const struct netcfg* old) {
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
    /* one transaction: the old table goes and the new one comes together (or the old one stays), never a moment without it */
    static struct nbuf b; batch_begin(&b);
    unsigned at = msg_begin(&b, (10 << 8) | 26 /* DESTROYTABLE: none is fine */, NLM_F_ACK, 1, 0); attr_str(&b, 1, "nexus"); msg_end(&b, at);
    at = msg_begin(&b, (10 << 8) | 0 /* NEWTABLE */, NLM_F_CREATE | NLM_F_ACK, 1, 0); attr_str(&b, 1, "nexus"); msg_end(&b, at);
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
static void write_nftables_conf(const struct netcfg* s) {
    FILE* f = fopen(NFT_CONF, "re");
    if (f) { char head[128] = ""; if (!fgets(head, sizeof(head), f)) head[0] = 0; if (!fgets(head, sizeof(head), f)) head[0] = 0; fclose(f); if (!strstr(head, "NexusOS")) return; }   /* the user's own file */
    f = fopen(NFT_CONF, "we"); if (!f) return;
    fprintf(f, "#!/usr/sbin/nft -f\n%s\n", NETCFG_MARKER);
    if (!s->firewall) { fprintf(f, "# firewall off\n"); fclose(f); return; }
    fprintf(f, "table inet nexus {\n  chain input {\n    type filter hook input priority 0; policy drop;\n"
               "    ct state invalid drop\n    ct state established,related accept\n    iif \"lo\" accept\n"
               "    meta l4proto ipv6-icmp accept\n    udp dport 546 accept\n");
    char list[100]; snprintf(list, sizeof(list), "%s", s->allow_tcp);
    for (char* save = NULL, *t = strtok_r(list, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) { long port = strtol(t, NULL, 10); if (port > 0 && port <= 65535) fprintf(f, "    tcp dport %ld accept\n", port); }
    fprintf(f, "    counter\n  }\n}\n"); fclose(f);
}
static bool user_nftables_conf(void) {
    FILE* f = fopen(NFT_CONF, "re"); if (!f) return false;
    char head[128] = "", second[128] = ""; if (!fgets(head, sizeof(head), f)) head[0] = 0; if (!fgets(second, sizeof(second), f)) second[0] = 0; fclose(f);
    return !strstr(second, "NexusOS") && !strstr(head, "NexusOS");
}
static int run_nft_file(void) {
    if (access("/usr/sbin/nft", X_OK)) return -ENOENT;
    pid_t child = fork(); if (child < 0) return -errno;
    if (!child) { int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 1); dup2(null, 2); } execl("/usr/sbin/nft", "nft", "-f", NFT_CONF, (char*)NULL); _exit(127); }
    return child_status(child) ? -EIO : 0;
}
int netcfg_apply(const struct netcfg* s, bool boot, const struct netcfg* old, char* message, size_t size) {
    int errors = 0, e;
    if ((e = write_text("/proc/sys/net/nexus/dhcp", s->dhcp ? "1" : "0")) < 0) { errors++; snprintf(message, size, "DHCP: %s", strerror(-e)); }
    if (!s->dhcp && s->static4[0] && (e = set_static4(s->static4)) < 0) { errors++; snprintf(message, size, "Static IPv4 %s: %s", s->static4, strerror(-e)); }
    if (old && !old->dhcp && old->static4[0] && (s->dhcp || strcmp(old->static4, s->static4))) remove_static4(old->static4);
    if ((e = apply_ipv6(s, old)) < 0) { errors++; snprintf(message, size, "IPv6 %s: %s", s->static6[0] ? s->static6 : "automatic", strerror(-e)); }
    if ((e = write_text("/proc/sys/net/nexus/dns", s->dns[0] ? s->dns : "\n")) < 0) { errors++; snprintf(message, size, "DNS: %s", strerror(-e)); }
    if (boot && user_nftables_conf() && !access("/usr/sbin/nft", X_OK)) {
        if ((e = run_nft_file()) < 0) { errors++; snprintf(message, size, "%s: nft failed", NFT_CONF); }
    } else if (s->firewall) {
        if ((e = firewall_on(s->allow_tcp)) < 0) { errors++; snprintf(message, size, "Firewall: %s", strerror(-e)); }
    } else if (!boot) firewall_off();
    if (!boot) write_nftables_conf(s);
    if (!errors) snprintf(message, size, "Network settings applied");
    return errors;
}

/* ---- nexus-netd client ---- */
static bool netd_exchange(const char* request, char* reply, size_t size) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", NETCFG_SOCKET);
    struct timeval tv = {30, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t length = strlen(request), used = 0;
    bool ok = !connect(s, (struct sockaddr*)&a, sizeof(a)) && root_peer(s) && send(s, request, length, MSG_NOSIGNAL) == (ssize_t)length;   /* (a request can carry a Wi-Fi password) */
    if (ok) shutdown(s, SHUT_WR);
    while (ok && used + 1 < size) { ssize_t n = read(s, reply + used, size - 1 - used); if (n <= 0) break; used += (size_t)n; }
    reply[used] = 0; close(s);
    return ok && used > 0;
}
bool netd_available(void) { char reply[64]; return netd_exchange("PING\n", reply, sizeof(reply)) && !strncmp(reply, "OK", 2); }
bool netd_request(const char* request, char* reply, size_t size, bool interactive, const char* app) {
    if (!netd_exchange(request, reply, size)) return false;
    if (!interactive || strncmp(reply, "AUTH-REQUIRED", 13)) return true;
    pid_t pid = fork();   /* the polkit agent: Aurora's authentication dialog asks the broker, which keeps the authorization */
    if (!pid) {
        execl("/bin/aurora-app", "aurora-app", "authenticate", NETCFG_ACTION, "--app", app && app[0] ? app : "Network", "--description", "change the network settings", (char*)NULL);
        _exit(2);
    }
    if (pid < 0) return true;
    int status = child_status(pid);
    if (status) { snprintf(reply, size, "DENIED %s", status == 1 ? "cancelled" : "not-authorized"); return true; }
    return netd_exchange(request, reply, size);
}
