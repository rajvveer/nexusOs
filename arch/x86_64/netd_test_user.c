/* The root network service and the session's lost network rights (tests/test_x64_netd.py): /sbin/init on a test disk
 * (root via /nexus/init-as-root) with /usr/libexec/{nexus-netd,nexus-polkitd,nexus-auth} and accounts nexus (uid 1000,
 * administrator, password), alice (1001, not an administrator). It starts the broker and netd as Aurora's root phase
 * does, then checks:
 *   - as uid 1000: rtnetlink address/route/link changes, nftables, SIOCSIF*, TUN creation and network sysctls are
 *     refused (EPERM/EACCES); raw sockets stay (owner_raw)
 *   - netd: the network.conf in the session's own folder (written by the test script) is not taken over
 *   - netd: SET and APPLY without authorization -> AUTH-REQUIRED; with a wrong password -> DENIED; after the broker
 *     authorized the session (the Aurora dialog's CHECK) -> OK and applied (the address appears, network.conf
 *     root-owned), kept for the next change; a non-administrator -> DENIED; root -> OK
 *   - the firewall's table is replaced as a whole: a second process never sees it missing while settings are applied
 *   - hostile netd requests (bad keys/values, missing END, 9 KiB, NUL bytes, a stalled client, WPA commands that change
 *     state, bad interface names, bad Wi-Fi hex) and hostile broker requests (negative/overflowing uids, missing
 *     fields, long passwords, bad action names, another subject, a stalled client, binary garbage)
 *   - FAT32 root: /var/lib/nexus is root-private, /etc/nexus root-writable only
 * Output "[64] NETD TEST PASS ..." per group, "[64] NETD TEST ALL PASSED" at the end. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <linux/if_tun.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NEXUS_PW "nexusPass1"
static int failures; static bool whole_reply;
#define CHECK(c) do { if (!(c)) { printf("[64] NETD TEST FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); failures++; } } while (0)

static bool exchange(const char* path, const void* request, size_t length, char* reply, size_t size, bool close_write) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    struct timeval tv = {30, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t used = 0;
    bool ok = !connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, request, length) == (ssize_t)length;
    if (ok && close_write) shutdown(s, SHUT_WR);
    while (ok && used + 1 < size) { ssize_t n = read(s, reply + used, size - 1 - used); if (n <= 0) break; used += (size_t)n; }
    reply[used] = 0; close(s); if (!whole_reply) reply[strcspn(reply, "\n")] = 0;
    return ok && used > 0;
}
static bool netd(const char* request, char* reply, size_t size) { return exchange("/run/nexus-netd.sock", request, strlen(request), reply, size, true); }
static bool broker(const char* request, char* reply, size_t size) { return exchange("/run/nexus-polkit.sock", request, strlen(request), reply, size, false); }
static bool starts(const char* text, const char* prefix) { return !strncmp(text, prefix, strlen(prefix)); }

static int nl_change(int protocol, void* message, unsigned length) {   /* the first NLMSG_ERROR code */
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, protocol); if (fd < 0) return -errno;
    if (send(fd, message, length, 0) < 0) { int e = -errno; close(fd); return e; }
    char buffer[4096]; int result = 1;
    struct pollfd p = {fd, POLLIN, 0};
    while (poll(&p, 1, 2000) > 0) {
        ssize_t n = recv(fd, buffer, sizeof(buffer), 0); if (n <= 0) break;
        for (struct nlmsghdr* h = (void*)buffer; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n))
            if (h->nlmsg_type == NLMSG_ERROR) { result = ((struct nlmsgerr*)NLMSG_DATA(h))->error; close(fd); return result; }
    }
    close(fd); return result;
}
struct rq { struct nlmsghdr h; union { struct ifaddrmsg a; struct rtmsg r; struct ifinfomsg l; } u; char attrs[128]; };
static void attr(struct nlmsghdr* h, unsigned short type, const void* data, unsigned length) {
    struct rtattr* r = (void*)((char*)h + NLMSG_ALIGN(h->nlmsg_len)); r->rta_type = type; r->rta_len = (unsigned short)RTA_LENGTH(length);
    memcpy(RTA_DATA(r), data, length); h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + RTA_SPACE(length);
}
static bool has_address(const char* text) {
    struct ifaddrs* list; bool found = false; if (getifaddrs(&list)) return false;
    for (struct ifaddrs* i = list; i; i = i->ifa_next) if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET) {
        char t[32]; inet_ntop(AF_INET, &((struct sockaddr_in*)i->ifa_addr)->sin_addr, t, sizeof(t)); if (!strcmp(t, text)) found = true;
    }
    freeifaddrs(list); return found;
}

/* Whether the firewall's table "nexus" exists (a dump of the tables): 1, 0, or -1 */
static int firewall_table(int fd) {
    struct { struct nlmsghdr h; uint8_t g[4]; } q = {{sizeof(q), (10 << 8) | 1 /* GETTABLE */, NLM_F_REQUEST | NLM_F_DUMP, 7, 0}, {0}};
    if (send(fd, &q, sizeof(q), 0) != (ssize_t)sizeof(q)) return -1;
    char buffer[8192]; struct pollfd p = {fd, POLLIN, 0}; int found = 0;
    while (poll(&p, 1, 5000) > 0) {
        ssize_t n = recv(fd, buffer, sizeof(buffer), 0); if (n <= 0) break;
        for (struct nlmsghdr* h = (void*)buffer; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_type == NLMSG_DONE) return found;
            if (h->nlmsg_type == NLMSG_ERROR) return -1;
            if (h->nlmsg_type == (10 << 8) && memmem(h, h->nlmsg_len, "nexus", 6)) found = 1;
        }
    }
    return -1;
}
static void firewall_stays(void) {   /* root */
    char reply[256]; int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER); CHECK(fd >= 0 && firewall_table(fd) == 1);
    int stop[2]; CHECK(!pipe2(stop, O_CLOEXEC)); fflush(stdout); pid_t watcher = fork();
    if (!watcher) {
        close(stop[1]); int looks = 0; struct pollfd p = {stop[0], POLLIN, 0}; close(fd); fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
        while (poll(&p, 1, 0) == 0) { int there = firewall_table(fd); if (there != 1) { printf("[64] NETD TEST firewall table: %d at look %d\n", there, looks); fflush(stdout); _exit(1); } looks++; }
        printf("[64] NETD TEST firewall table there in %d looks\n", looks); fflush(stdout); _exit(looks >= 20 ? 0 : 2);
    }
    close(stop[0]); for (int i = 0; i < 6; i++) CHECK(netd("APPLY\n", reply, sizeof(reply)) && starts(reply, "OK"));
    close(stop[1]); int status = 0; CHECK(waitpid(watcher, &status, 0) == watcher && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(netd("SET\nfirewall=0\nEND\n", reply, sizeof(reply)) && starts(reply, "OK") && firewall_table(fd) == 0); close(fd);
    printf("[64] NETD TEST PASS the firewall stays up while the settings are applied again, and goes when it is switched off\n");
}

static void unprivileged_network(void) {   /* uid 1000 */
    unsigned eth0 = if_nametoindex("eth0"); CHECK(eth0 != 0);
    struct rq q; memset(&q, 0, sizeof(q)); struct in_addr a; inet_pton(AF_INET, "10.0.2.99", &a);
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)); q.h.nlmsg_type = RTM_NEWADDR; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE; q.h.nlmsg_seq = 1;
    q.u.a.ifa_family = AF_INET; q.u.a.ifa_prefixlen = 24; q.u.a.ifa_index = eth0; attr(&q.h, IFA_LOCAL, &a, 4); attr(&q.h, IFA_ADDRESS, &a, 4);
    CHECK(nl_change(NETLINK_ROUTE, &q, q.h.nlmsg_len) == -EPERM);
    memset(&q, 0, sizeof(q)); q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg)); q.h.nlmsg_type = RTM_NEWROUTE; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE; q.h.nlmsg_seq = 2;
    q.u.r.rtm_family = AF_INET; q.u.r.rtm_table = RT_TABLE_MAIN; q.u.r.rtm_protocol = RTPROT_STATIC; q.u.r.rtm_type = RTN_UNICAST; q.u.r.rtm_dst_len = 8;
    struct in_addr d; inet_pton(AF_INET, "10.99.0.0", &d); attr(&q.h, RTA_DST, &d, 4); attr(&q.h, RTA_OIF, &eth0, 4);
    CHECK(nl_change(NETLINK_ROUTE, &q, q.h.nlmsg_len) == -EPERM);
    memset(&q, 0, sizeof(q)); q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)); q.h.nlmsg_type = RTM_NEWLINK; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL; q.h.nlmsg_seq = 3;
    attr(&q.h, IFLA_IFNAME, "evil0", 6);
    struct rtattr* info = (void*)((char*)&q.h + NLMSG_ALIGN(q.h.nlmsg_len)); unsigned at = q.h.nlmsg_len; attr(&q.h, IFLA_LINKINFO, NULL, 0);
    attr(&q.h, IFLA_INFO_KIND, "dummy", 6); info->rta_len = (unsigned short)(q.h.nlmsg_len - at);
    CHECK(nl_change(NETLINK_ROUTE, &q, q.h.nlmsg_len) == -EPERM);
    memset(&q, 0, sizeof(q)); q.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)); q.h.nlmsg_type = RTM_NEWLINK; q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK; q.h.nlmsg_seq = 4;
    q.u.l.ifi_index = (int)eth0; q.u.l.ifi_flags = 0; q.u.l.ifi_change = IFF_UP;   /* take eth0 down */
    CHECK(nl_change(NETLINK_ROUTE, &q, q.h.nlmsg_len) == -EPERM);
    /* nf_tables: a batch with NEWTABLE */
    struct { struct nlmsghdr b; uint8_t g[4]; struct nlmsghdr t; uint8_t tg[4]; uint16_t na[2]; char name[8]; struct nlmsghdr e; uint8_t eg[4]; } nft;
    memset(&nft, 0, sizeof(nft));
    nft.b = (struct nlmsghdr){sizeof(nft.b) + 4, 16, NLM_F_REQUEST, 1, 0}; nft.g[3] = 10;
    nft.t = (struct nlmsghdr){sizeof(nft.t) + 4 + 4 + 8, (10 << 8) | 0, NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK, 2, 0}; nft.tg[0] = 1;
    nft.na[0] = 4 + 5; nft.na[1] = 1; memcpy(nft.name, "evil", 5);
    nft.e = (struct nlmsghdr){sizeof(nft.e) + 4, 17, NLM_F_REQUEST, 3, 0}; nft.eg[3] = 10;
    int r = nl_change(NETLINK_NETFILTER, &nft, sizeof(nft)); CHECK(r == -EPERM);
    /* sysctls and ioctls */
    int fd = open("/proc/sys/net/nexus/dhcp", O_WRONLY); CHECK(fd < 0 || (write(fd, "0", 1) < 0 && errno == EPERM)); if (fd >= 0) close(fd);
    fd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY); CHECK(fd < 0 || (write(fd, "1", 1) < 0 && errno == EPERM)); if (fd >= 0) close(fd);
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0); struct ifreq ifr; memset(&ifr, 0, sizeof(ifr)); snprintf(ifr.ifr_name, IFNAMSIZ, "eth0");
    struct sockaddr_in* sin = (void*)&ifr.ifr_addr; sin->sin_family = AF_INET; inet_pton(AF_INET, "10.0.2.98", &sin->sin_addr);
    errno = 0; CHECK(ioctl(s, SIOCSIFADDR, &ifr) == -1 && errno == EPERM);
    ifr.ifr_mtu = 1280; errno = 0; CHECK(ioctl(s, SIOCSIFMTU, &ifr) == -1 && errno == EPERM);
    close(s);
    fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    if (fd >= 0) { memset(&ifr, 0, sizeof(ifr)); ifr.ifr_flags = IFF_TUN | IFF_NO_PI; errno = 0; CHECK(ioctl(fd, TUNSETIFF, &ifr) == -1 && errno == EPERM); close(fd); }
    s = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP); CHECK(s >= 0); if (s >= 0) close(s);   /* CAP_NET_RAW stays (owner_raw) */
    CHECK(!has_address("10.0.2.99") && !has_address("10.0.2.98"));
    printf("[64] NETD TEST PASS uid 1000: rtnetlink addr/route/link, nftables, SIOCSIFADDR/MTU, TUN, network sysctls -> EPERM; raw sockets kept\n");
}
static void session_changes(void) {   /* uid 1000, administrator with a password */
    char reply[512];
    CHECK(netd("PING\n", reply, sizeof(reply)) && starts(reply, "OK nexus-netd"));
    CHECK(netd("GET\n", reply, sizeof(reply)) && strstr(reply, "# Managed by NexusOS"));
    CHECK(netd("APPLY\n", reply, sizeof(reply)) && !strcmp(reply, "AUTH-REQUIRED"));
    CHECK(netd("APPLY\nAUTH wrongPassword\n", reply, sizeof(reply)) && starts(reply, "DENIED"));
    const char* set = "SET\ndhcp=0\nstatic4=10.0.2.77/24 10.0.2.2\ndns=10.0.2.3,search=corp.test\nfirewall=0\nEND\n";
    CHECK(netd(set, reply, sizeof(reply)) && !strcmp(reply, "AUTH-REQUIRED"));
    char wrong[256]; snprintf(wrong, sizeof(wrong), "SET\nAUTH wrongPassword\ndhcp=0\nstatic4=10.0.2.77/24 10.0.2.2\nEND\n");
    CHECK(netd(wrong, reply, sizeof(reply)) && starts(reply, "DENIED"));
    CHECK(!has_address("10.0.2.77"));
    /* what the Aurora authentication dialog does: CHECK with the broker (auth_admin_keep remembers it) */
    CHECK(broker("CHECK 1000 org.nexus.network.configure " NEXUS_PW "\n", reply, sizeof(reply)) && !strcmp(reply, "AUTHORIZED"));
    CHECK(broker("QUERY 1000 org.nexus.network.configure\n", reply, sizeof(reply)) && !strcmp(reply, "AUTHORIZED"));
    CHECK(netd(set, reply, sizeof(reply)) && starts(reply, "OK"));
    CHECK(has_address("10.0.2.77"));
    struct stat st; CHECK(stat("/etc/nexus/network.conf", &st) == 0 && st.st_uid == 0);
    char text[600] = ""; int fd = open("/etc/nexus/network.conf", O_RDONLY); if (fd >= 0) { ssize_t n = read(fd, text, sizeof(text) - 1); text[n > 0 ? n : 0] = 0; close(fd); }
    CHECK(strstr(text, "static4=10.0.2.77/24 10.0.2.2") && strstr(text, "dhcp=0"));
    fd = open("/etc/nexus/network.conf", O_WRONLY); CHECK(fd < 0); if (fd >= 0) close(fd);   /* the session cannot write it */
    CHECK(netd("APPLY\n", reply, sizeof(reply)) && starts(reply, "OK"));
    /* kept: one more change without a dialog, then back to DHCP */
    CHECK(netd("SET\ndhcp=1\nstatic4=\nEND\n", reply, sizeof(reply)) && starts(reply, "OK"));
    CHECK(!has_address("10.0.2.77"));
    printf("[64] NETD TEST PASS authorization: AUTH-REQUIRED, wrong password DENIED, broker-authorized change applied and kept 5 min\n");
}
static void other_program(void) {   /* uid 1000: what the user allowed session_changes()'s process a moment ago is not this one's */
    char reply[256], line[100]; CHECK(netd("SET\ndhcp=1\nEND\n", reply, sizeof(reply)) && !strcmp(reply, "AUTH-REQUIRED"));
    CHECK(broker("QUERY 1000 org.nexus.network.configure\n", reply, sizeof(reply)) && !strcmp(reply, "CHALLENGE"));
    /* a dialog names the program that started it */
    snprintf(line, sizeof(line), "CHECK 1000:%d org.nexus.network.configure " NEXUS_PW "\n", (int)getpid()); fflush(stdout);
    pid_t dialog = fork(); if (!dialog) _exit(broker(line, reply, sizeof(reply)) && !strcmp(reply, "AUTHORIZED") ? 0 : 1);
    int status = 1; CHECK(waitpid(dialog, &status, 0) == dialog && !status);
    CHECK(netd("SET\ndhcp=1\nEND\n", reply, sizeof(reply)) && starts(reply, "OK"));
    pid_t child = fork(); if (!child) _exit(netd("SET\ndhcp=1\nEND\n", reply, sizeof(reply)) && !strcmp(reply, "AUTH-REQUIRED") ? 0 : 1);
    CHECK(waitpid(child, &status, 0) == child && !status);
    CHECK(broker("QUERY 1000:1 org.nexus.network.configure\n", reply, sizeof(reply)) && !strcmp(reply, "CHALLENGE"));   /* root's process */
    printf("[64] NETD TEST PASS an authorization is kept for the program that asked, not for others of the same user\n");
}
static void hostile_netd(void) {   /* uid 1000 */
    char reply[512];
    CHECK(netd("SET\nbogus=1\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID bogus"));
    CHECK(netd("SET\nstatic4=300.1.1.1/24\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID static4"));
    CHECK(netd("SET\nstatic4=10.0.0.1/33\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID static4"));
    CHECK(netd("SET\nstatic4=127.0.0.5/8\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID static4"));
    CHECK(netd("SET\nstatic6=fe80::1/64\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID static6"));
    CHECK(netd("SET\nallow_tcp=22,0\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID allow_tcp"));
    CHECK(netd("SET\nallow_tcp=70000\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID allow_tcp"));
    CHECK(netd("SET\ndns=1.1.1.1;reboot\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID dns"));
    CHECK(netd("SET\ndns=search=../../etc\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID dns"));
    CHECK(netd("SET\ndhcp=2\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID dhcp"));
    CHECK(netd("SET\ndhcp=0\n", reply, sizeof(reply)) && starts(reply, "INVALID no END"));
    CHECK(netd("SET\nstatic4=10.0.2.5/24\tx\nEND\n", reply, sizeof(reply)) && starts(reply, "INVALID static4"));
    static char big[9216]; memset(big, 'a', sizeof(big)); memcpy(big, "SET\nfirewall=", 13); big[sizeof(big) - 1] = '\n';
    CHECK(exchange("/run/nexus-netd.sock", big, sizeof(big), reply, sizeof(reply), true) && starts(reply, "INVALID request too large"));
    CHECK(exchange("/run/nexus-netd.sock", "SET\nfire\0wall=1\nEND\n", 20, reply, sizeof(reply), true) && starts(reply, "INVALID malformed"));
    CHECK(netd("GARBAGE\n", reply, sizeof(reply)) && starts(reply, "INVALID unknown"));
    CHECK(netd("\n", reply, sizeof(reply)) && starts(reply, "INVALID"));
    CHECK(netd("WPA wlan0 SET_NETWORK 0 ssid \"x\"\n", reply, sizeof(reply)) && starts(reply, "FAIL not-allowed"));
    CHECK(netd("WPA ../../x STATUS\n", reply, sizeof(reply)) && starts(reply, "FAIL not-allowed"));
    CHECK(netd("WPA eth0 STATUS\n", reply, sizeof(reply)) && starts(reply, "FAIL not-allowed"));
    CHECK(netd("WIFI-CONNECT wlan9 zz WPA2 3132333435363738\n", reply, sizeof(reply)) && starts(reply, "INVALID"));
    CHECK(netd("WIFI-CONNECT eth0 41 Open\n", reply, sizeof(reply)) && starts(reply, "INVALID"));
    CHECK(netd("WIFI-START ../x\n", reply, sizeof(reply)) && starts(reply, "INVALID"));
    /* a stalled client: netd gives up on it after 5 s, and the next one does not wait for that */
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); struct sockaddr_un a = {.sun_family = AF_UNIX}; strcpy(a.sun_path, "/run/nexus-netd.sock");
    CHECK(s >= 0 && !connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, "SE", 2) == 2);
    time_t t0 = time(NULL); CHECK(netd("PING\n", reply, sizeof(reply)) && starts(reply, "OK"));
    CHECK(time(NULL) - t0 <= 3);
    char r2[64] = ""; ssize_t n = read(s, r2, sizeof(r2) - 1); CHECK(n > 0 && starts(r2, "INVALID timeout")); close(s);
    for (int i = 0; i < 100; i++) { s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (!connect(s, (struct sockaddr*)&a, sizeof(a))) (void)!write(s, "PING\n", 5); close(s); }
    CHECK(netd("PING\n", reply, sizeof(reply)) && starts(reply, "OK"));
    printf("[64] NETD TEST PASS hostile requests to nexus-netd refused (values, size, NUL, stalled client, WPA/Wi-Fi, flood)\n");
}
static void hostile_broker(void) {   /* uid 1000 */
    char reply[256];
    const char* bad[] = {"QUERY -1 org.nexus.policy.query\n", "QUERY 1000\n", "QUERY 99999999999 org.nexus.policy.query\n", "QUERY 1000 org/nexus/x\n",
                         "QUERY 1000 org.nexus.policy.query extra\n", "QUERY  1000 org.nexus.policy.query\n", "check 1000 org.nexus.policy.query\n", "\n",
                         "QUERY 1000: org.nexus.policy.query\n", "QUERY 1000:0 org.nexus.policy.query\n", "QUERY 1000:x org.nexus.policy.query\n", "QUERY :1 org.nexus.policy.query\n"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) CHECK(broker(bad[i], reply, sizeof(reply)) && starts(reply, "DENIED malformed"));
    char longpw[400]; memset(longpw, 'p', sizeof(longpw)); memcpy(longpw, "CHECK 1000 org.nexus.network.configure ", 39); longpw[sizeof(longpw) - 2] = '\n'; longpw[sizeof(longpw) - 1] = 0;
    CHECK(broker(longpw, reply, sizeof(reply)) && starts(reply, "DENIED malformed"));
    CHECK(broker("QUERY 0 org.nexus.network.configure\n", reply, sizeof(reply)) && !strcmp(reply, "DENIED subject-mismatch"));
    CHECK(broker("CHECK 1001 org.nexus.network.configure x\n", reply, sizeof(reply)) && !strcmp(reply, "DENIED subject-mismatch"));
    CHECK(broker("QUERY 1000 org.nexus.no.such.action\n", reply, sizeof(reply)) && starts(reply, "DENIED"));
    CHECK(exchange("/run/nexus-polkit.sock", "\x01\x02\xff\xfe garbage\n", 13, reply, sizeof(reply), false) && starts(reply, "DENIED malformed"));
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); struct sockaddr_un a = {.sun_family = AF_UNIX}; strcpy(a.sun_path, "/run/nexus-polkit.sock");
    CHECK(s >= 0 && !connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, "QUERY 10", 8) == 8);
    time_t t0 = time(NULL); CHECK(broker("QUERY 1000 org.nexus.policy.query\n", reply, sizeof(reply)) && !strcmp(reply, "AUTHORIZED"));
    CHECK(time(NULL) - t0 <= 3); close(s);
    printf("[64] NETD TEST PASS hostile broker requests: malformed, another subject, unknown action, stalled client, garbage\n");
}
static void non_admin(void) {   /* uid 1001 */
    char reply[256];
    CHECK(netd("SET\ndhcp=1\nEND\n", reply, sizeof(reply)) && starts(reply, "DENIED not-an-administrator"));
    CHECK(netd("APPLY\n", reply, sizeof(reply)) && starts(reply, "DENIED not-an-administrator"));
    printf("[64] NETD TEST PASS non-administrator denied\n");
}
static int as_user(unsigned uid, void (*body)(void)) {
    pid_t pid = fork();
    if (!pid) {
        if (setgroups(0, NULL) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid)) _exit(90);
        body(); fflush(stdout); _exit(failures ? 1 : 0);
    }
    int status = 0; waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 99;
}
static pid_t start(const char* path, const char* name, const char* socket_path) {
    pid_t pid = fork(); if (!pid) { execl(path, name, (char*)NULL); _exit(127); }
    for (int i = 0; i < 100; i++) { struct stat st; if (!stat(socket_path, &st) && S_ISSOCK(st.st_mode)) return pid; usleep(100000); }
    return -1;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() == 1) { mkdir("/run", 0755); mkdir("/tmp", 01777); }
    struct statfs fs; bool fat = !statfs("/", &fs) && fs.f_type == 0x4d44;
    printf("[64] NETD TEST start root=%s uid=%d\n", fat ? "FAT32" : "ext4", (int)getuid());
    pid_t polkitd = start("/usr/libexec/nexus-polkitd", "nexus-polkitd", "/run/nexus-polkit.sock"); CHECK(polkitd > 0);
    pid_t netd_pid = start("/usr/libexec/nexus-netd", "nexus-netd", "/run/nexus-netd.sock"); CHECK(netd_pid > 0);
    bool leased = false; for (int i = 0; i < 100 && !leased; i++) { leased = has_address("10.0.2.15"); if (!leased) usleep(100000); }
    CHECK(leased);   /* the boot settings (dhcp=1): the kernel's DHCP client got QEMU's lease */
    char settings[900]; whole_reply = true;   /* the session's own file says firewall=1, allow_tcp=22,8080 */
    CHECK(!access("/home/nexus/.aurora/network.conf", R_OK) && netd("GET\n", settings, sizeof(settings)) && strstr(settings, "firewall=0\n") && strstr(settings, "allow_tcp=22\n"));
    whole_reply = false; printf("[64] NETD TEST PASS the settings in the session's own folder are not taken over\n");
    CHECK(as_user(1000, unprivileged_network) == 0);
    CHECK(as_user(1000, session_changes) == 0);
    CHECK(as_user(1000, other_program) == 0);
    CHECK(as_user(1000, hostile_netd) == 0);
    CHECK(as_user(1000, hostile_broker) == 0);
    CHECK(as_user(1001, non_admin) == 0);
    char reply[256];   /* root: authorized without the broker's challenge */
    CHECK(netd("SET\ndhcp=1\nfirewall=1\nallow_tcp=22,80\nEND\n", reply, sizeof(reply)) && starts(reply, "OK"));
    printf("[64] NETD TEST PASS root changes without a dialog\n");
    firewall_stays();
    if (fat) {   /* kernel policy: /var/lib/nexus root-private, /etc/nexus root-writable */
        mkdir("/var/lib/nexus", 0700); int fd = open("/var/lib/nexus/probe", O_WRONLY | O_CREAT | O_TRUNC, 0600); CHECK(fd >= 0 && write(fd, "x", 1) == 1); if (fd >= 0) close(fd);
        pid_t pid = fork();
        if (!pid) {
            if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) _exit(90);
            int bad = 0; errno = 0;
            if (open("/var/lib/nexus/probe", O_RDONLY) >= 0 || errno != EACCES) bad |= 1;
            if (open("/etc/nexus/network.conf", O_WRONLY) >= 0) bad |= 2;
            if (open("/etc/nexus/evil", O_WRONLY | O_CREAT, 0644) >= 0) bad |= 4;
            if (open("/etc/nexus/network.conf", O_RDONLY) < 0) bad |= 8;   /* world-readable */
            _exit(bad);
        }
        int status = 0; waitpid(pid, &status, 0); CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        unlink("/var/lib/nexus/probe");
        printf("[64] NETD TEST PASS FAT32 root: /var/lib/nexus root-private, /etc/nexus root-writable, readable by the session\n");
    }
    CHECK(netd_pid <= 0 || waitpid(netd_pid, NULL, WNOHANG) == 0);   /* netd survived every hostile request */
    printf(failures ? "[64] NETD TEST FAILED failures=%d\n" : "[64] NETD TEST ALL PASSED\n", failures);
    if (polkitd > 0) kill(polkitd, SIGTERM);
    if (netd_pid > 0) kill(netd_pid, SIGTERM);
    while (wait(NULL) > 0 || errno == EINTR) {}   /* the session ends when init's children are gone */
    return failures ? 1 : 0;
}
