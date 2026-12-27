/* Network namespace campaign (tests/test_x64_netns.py, kernel campaign /nexus/test-netns, run as root): real
 * per-namespace stacks (net3b). Two namespaces A and B wired to a bridge in the initial namespace by veth pairs built
 * with raw rtnetlink (one peer created directly in A with VETH_INFO_PEER + IFLA_NET_NS_FD, the other created here and
 * moved into B with IFLA_NET_NS_FD and renamed), plus a routed namespace C behind a plain veth. Checks: a new
 * namespace's lo (down, then 127.0.0.1/::1 when brought up), the same port bound in every namespace, ping and TCP/UDP
 * both ways (1 MiB streams verified), routing between namespaces through the host only with ip_forward=1, per-namespace
 * sysctls and /proc/net, a socket keeping its namespace alive after every process left it,
 * deleting a veth end deleting its peer, a namespace's death deleting its veth peers, the
 * permission rules (CAP_NET_ADMIN over the namespace's owner) and hostile netlink input, Android's network shadow
 * (PR_NEXUS_NET_SHADOW: the initial namespace only), the namespace of io_uring's worker threads. The kernel compares its page
 * count before and after (every namespace, interface, socket and connection reclaimed). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_link.h>
#include <linux/io_uring.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int last_status;   /* the exit status of the last in_ns part (its failure code) */
#define FAIL(...) do { printf("[64] FAIL: " __VA_ARGS__); printf(" (errno %d, last part status %d)\n", errno, last_status); fflush(stdout); exit(1); } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)
#define PASS(...) do { printf("[64] NETNS PASS: " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

/* ---- rtnetlink ---- */
struct req { struct nlmsghdr h; struct ifinfomsg i; char attrs[1024]; };
static void attr(struct nlmsghdr* h, unsigned type, const void* data, unsigned length) {
    struct rtattr* a = (struct rtattr*)((char*)h + NLMSG_ALIGN(h->nlmsg_len));
    a->rta_type = (unsigned short)type; a->rta_len = (unsigned short)RTA_LENGTH(length);
    if (length) memcpy(RTA_DATA(a), data, length);
    h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + RTA_ALIGN(a->rta_len);
}
static struct rtattr* nest_begin(struct nlmsghdr* h, unsigned type) { struct rtattr* a = (struct rtattr*)((char*)h + NLMSG_ALIGN(h->nlmsg_len)); attr(h, type, NULL, 0); return a; }
static void nest_end(struct nlmsghdr* h, struct rtattr* a) { a->rta_len = (unsigned short)((char*)h + h->nlmsg_len - (char*)a); }
static int nl_talk(struct nlmsghdr* h) {   /* 0 or -errno from the kernel's ACK */
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE); if (fd < 0) return -errno;
    static unsigned seq; h->nlmsg_seq = ++seq; h->nlmsg_flags |= NLM_F_REQUEST | NLM_F_ACK;
    if (send(fd, h, h->nlmsg_len, 0) < 0) { int e = errno; close(fd); return -e; }
    char buffer[8192]; int result = -EIO;
    for (;;) {
        ssize_t n = recv(fd, buffer, sizeof(buffer), 0); if (n <= 0) break;
        struct nlmsghdr* r = (struct nlmsghdr*)buffer; bool done = false;
        for (; NLMSG_OK(r, (unsigned)n); r = NLMSG_NEXT(r, n)) if (r->nlmsg_type == NLMSG_ERROR) { result = ((struct nlmsgerr*)NLMSG_DATA(r))->error; done = true; }
        if (done) break;
    }
    close(fd); return result;
}
static void link_req(struct req* r, int type, int flags, int index) {
    memset(r, 0, sizeof(*r)); r->h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)); r->h.nlmsg_type = (unsigned short)type;
    r->h.nlmsg_flags = (unsigned short)flags; r->i.ifi_family = AF_UNSPEC; r->i.ifi_index = index;
}
/* veth `name` here, its peer `peer` in the namespace of nsfd (-1: here) */
static int veth_add(const char* name, const char* peer, int nsfd) {
    struct req r; link_req(&r, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, 0);
    attr(&r.h, IFLA_IFNAME, name, strlen(name) + 1);
    struct rtattr* info = nest_begin(&r.h, IFLA_LINKINFO);
    attr(&r.h, IFLA_INFO_KIND, "veth", 5);
    struct rtattr* data = nest_begin(&r.h, IFLA_INFO_DATA);
    struct rtattr* p = nest_begin(&r.h, VETH_INFO_PEER);
    struct ifinfomsg pi = {0}; pi.ifi_family = AF_UNSPEC;
    memcpy((char*)&r.h + r.h.nlmsg_len, &pi, sizeof(pi)); r.h.nlmsg_len += sizeof(pi);
    attr(&r.h, IFLA_IFNAME, peer, strlen(peer) + 1);
    if (nsfd >= 0) { uint32_t fd = (uint32_t)nsfd; attr(&r.h, IFLA_NET_NS_FD, &fd, 4); }
    nest_end(&r.h, p); nest_end(&r.h, data); nest_end(&r.h, info);
    return nl_talk(&r.h);
}
static int bridge_add(const char* name, int vlan_filtering) {
    struct req r; link_req(&r, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, 0);
    attr(&r.h, IFLA_IFNAME, name, strlen(name) + 1);
    struct rtattr* info = nest_begin(&r.h, IFLA_LINKINFO);
    attr(&r.h, IFLA_INFO_KIND, "bridge", 7);
    struct rtattr* data = nest_begin(&r.h, IFLA_INFO_DATA);
    uint32_t stp = 0; attr(&r.h, IFLA_BR_STP_STATE, &stp, 4);
    if (vlan_filtering >= 0) { uint8_t v = (uint8_t)vlan_filtering; attr(&r.h, IFLA_BR_VLAN_FILTERING, &v, 1); }
    nest_end(&r.h, data); nest_end(&r.h, info);
    return nl_talk(&r.h);
}
static int link_set(const char* name, int up, int master, int nsfd, const char* rename) {
    unsigned index = if_nametoindex(name); if (!index) return -ENODEV;
    struct req r; link_req(&r, RTM_NEWLINK, 0, (int)index);
    if (up >= 0) { r.i.ifi_change = IFF_UP; r.i.ifi_flags = up ? IFF_UP : 0; }
    if (master >= 0) { uint32_t m = (uint32_t)master; attr(&r.h, IFLA_MASTER, &m, 4); }
    if (nsfd >= 0) { uint32_t fd = (uint32_t)nsfd; attr(&r.h, IFLA_NET_NS_FD, &fd, 4); }
    if (rename) attr(&r.h, IFLA_IFNAME, rename, strlen(rename) + 1);
    return nl_talk(&r.h);
}
static int link_del(const char* name) {
    unsigned index = if_nametoindex(name); if (!index) return -ENODEV;
    struct req r; link_req(&r, RTM_DELLINK, 0, (int)index); return nl_talk(&r.h);
}
static int addr_add(const char* name, const char* ip, int plen) {
    struct { struct nlmsghdr h; struct ifaddrmsg a; char attrs[64]; } r; memset(&r, 0, sizeof(r));
    r.h.nlmsg_len = NLMSG_LENGTH(sizeof(r.a)); r.h.nlmsg_type = RTM_NEWADDR; r.h.nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
    r.a.ifa_family = AF_INET; r.a.ifa_prefixlen = (unsigned char)plen; r.a.ifa_index = if_nametoindex(name);
    if (!r.a.ifa_index) return -ENODEV;
    struct in_addr a; inet_pton(AF_INET, ip, &a);
    attr(&r.h, IFA_LOCAL, &a, 4); attr(&r.h, IFA_ADDRESS, &a, 4);
    return nl_talk(&r.h);
}
static int route_default(const char* gateway) {
    struct { struct nlmsghdr h; struct rtmsg m; char attrs[64]; } r; memset(&r, 0, sizeof(r));
    r.h.nlmsg_len = NLMSG_LENGTH(sizeof(r.m)); r.h.nlmsg_type = RTM_NEWROUTE; r.h.nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
    r.m.rtm_family = AF_INET; r.m.rtm_table = RT_TABLE_MAIN; r.m.rtm_protocol = RTPROT_BOOT; r.m.rtm_scope = RT_SCOPE_UNIVERSE; r.m.rtm_type = RTN_UNICAST;
    struct in_addr g; inet_pton(AF_INET, gateway, &g); attr(&r.h, RTA_GATEWAY, &g, 4);
    return nl_talk(&r.h);
}
/* links of the current namespace (RTM_GETLINK dump): count, and the IFLA_MASTER / IFLA_LINK_NETNSID of `name` */
static int link_dump(const char* name, int* master, int* netnsid) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE); CHECK(fd >= 0, "netlink socket");
    struct req r; link_req(&r, RTM_GETLINK, NLM_F_DUMP | NLM_F_REQUEST, 0); r.h.nlmsg_seq = 77;
    CHECK(send(fd, &r.h, r.h.nlmsg_len, 0) > 0, "RTM_GETLINK dump");
    int count = 0; if (master) *master = -1; if (netnsid) *netnsid = -1;
    char buffer[16384];
    for (bool done = false; !done;) {
        ssize_t n = recv(fd, buffer, sizeof(buffer), 0); CHECK(n > 0, "dump receive");
        for (struct nlmsghdr* h = (struct nlmsghdr*)buffer; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_type == NLMSG_DONE) { done = true; break; }
            if (h->nlmsg_type != RTM_NEWLINK) continue;
            count++;
            struct ifinfomsg* info = NLMSG_DATA(h); int length = (int)IFLA_PAYLOAD(h); const char* ifname = ""; int m = -1, id = -1;
            for (struct rtattr* a = IFLA_RTA(info); RTA_OK(a, length); a = RTA_NEXT(a, length)) {
                if (a->rta_type == IFLA_IFNAME) ifname = RTA_DATA(a);
                if (a->rta_type == IFLA_MASTER) m = (int)*(uint32_t*)RTA_DATA(a);
                if (a->rta_type == IFLA_LINK_NETNSID) id = *(int32_t*)RTA_DATA(a);
            }
            if (name && !strcmp(ifname, name)) { if (master) *master = m; if (netnsid) *netnsid = id; }
        }
    }
    close(fd); return count;
}

/* ---- namespaces ---- */
struct ns { pid_t pid; int fd, release; };
static struct ns ns_new(void) {   /* a process holding a fresh network namespace (lo brought up when up=1) */
    int ready[2], release[2]; CHECK(!pipe(ready) && !pipe(release), "pipe");
    pid_t pid = fork(); CHECK(pid >= 0, "fork");
    if (!pid) {
        close(ready[0]); close(release[1]);
        if (unshare(CLONE_NEWNET)) _exit(2);
        char c = 1; if (write(ready[1], &c, 1) != 1) _exit(3);
        if (read(release[0], &c, 1) < 0) _exit(4);
        _exit(0);
    }
    close(ready[1]); close(release[0]);
    char c; CHECK(read(ready[0], &c, 1) == 1, "namespace holder ready"); close(ready[0]);
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/ns/net", pid);
    struct ns n = {pid, open(path, O_RDONLY | O_CLOEXEC), release[1]};
    CHECK(n.fd >= 0, "open %s", path);
    return n;
}
static void ns_end(struct ns* n) {
    close(n->release); int status; CHECK(waitpid(n->pid, &status, 0) == n->pid && WIFEXITED(status) && !WEXITSTATUS(status), "holder exit");
    close(n->fd); n->fd = -1;
}
typedef int (*ns_fn)(void* argument);
static int in_ns(int nsfd, ns_fn fn, void* argument) {   /* run fn in a child inside the namespace; its exit status */
    fflush(stdout);
    pid_t pid = fork(); CHECK(pid >= 0, "fork");
    if (!pid) { if (nsfd >= 0 && setns(nsfd, CLONE_NEWNET)) { printf("setns errno %d\n", errno); _exit(90); } _exit(fn(argument)); }
    int status; CHECK(waitpid(pid, &status, 0) == pid, "waitpid");
    last_status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return last_status;
}
static pid_t in_ns_background(int nsfd, ns_fn fn, void* argument) {
    fflush(stdout);
    pid_t pid = fork(); CHECK(pid >= 0, "fork");
    if (!pid) { if (nsfd >= 0 && setns(nsfd, CLONE_NEWNET)) _exit(90); _exit(fn(argument)); }
    return pid;
}
static int reap(pid_t pid) { int status; if (waitpid(pid, &status, 0) != pid) return -1; return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status); }
static int if_flags(const char* name) {
    int s = socket(AF_INET, SOCK_DGRAM, 0); struct ifreq ifr; memset(&ifr, 0, sizeof(ifr)); strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    int r = ioctl(s, SIOCGIFFLAGS, &ifr); close(s); return r ? -1 : ifr.ifr_flags;
}
static int if_up(const char* name) {
    int s = socket(AF_INET, SOCK_DGRAM, 0); struct ifreq ifr; memset(&ifr, 0, sizeof(ifr)); strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    int r = ioctl(s, SIOCGIFFLAGS, &ifr); if (!r) { ifr.ifr_flags |= IFF_UP; r = ioctl(s, SIOCSIFFLAGS, &ifr); }
    close(s); return r;
}
static int write_file(const char* path, const char* text) {
    int fd = open(path, O_WRONLY); if (fd < 0) return -errno;
    ssize_t n = write(fd, text, strlen(text)); int e = errno; close(fd); return n < 0 ? -e : 0;
}
static int read_file(const char* path, char* out, size_t capacity) {
    int fd = open(path, O_RDONLY); if (fd < 0) return -errno;
    ssize_t n = read(fd, out, capacity - 1); close(fd); if (n < 0) return -errno; out[n] = 0; return (int)n;
}

/* ---- traffic ---- */
static uint8_t pattern(uint64_t i) { return (uint8_t)((i * 131 + 7) ^ (i >> 9)); }
struct server { const char* ip; int port, connections; bool udp; char tag; };
static int tcp_server(void* argument) {   /* echoes every connection's bytes; first byte sent is the tag */
    struct server* s = argument;
    int fd = socket(AF_INET, SOCK_STREAM, 0); int one = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {AF_INET, htons((uint16_t)s->port), {0}, {0}}; inet_pton(AF_INET, s->ip, &a.sin_addr);
    if (bind(fd, (struct sockaddr*)&a, sizeof(a)) || listen(fd, 8)) { printf("server bind %s:%d errno %d\n", s->ip, s->port, errno); return 10; }
    printf("[64] NETNS SERVER %c READY %s:%d\n", s->tag, s->ip, s->port); fflush(stdout);
    for (int k = 0; k < s->connections; k++) {
        struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 20000) <= 0) return 11;
        int c = accept(fd, NULL, NULL); if (c < 0) return 12;
        if (write(c, &s->tag, 1) != 1) return 13;
        char buffer[16384]; ssize_t n;
        while ((n = read(c, buffer, sizeof(buffer))) > 0) for (ssize_t done = 0; done < n;) { ssize_t w = write(c, buffer + done, (size_t)(n - done)); if (w <= 0) return 14; done += w; }
        close(c);
    }
    close(fd); return 0;
}
static int wait_ready(int port) { (void)port; usleep(150000); return 0; }
/* connect, read the tag, stream `bytes` and check the echo; returns the tag or -1 */
static int tcp_echo(const char* ip, int port, uint64_t bytes) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = {AF_INET, htons((uint16_t)port), {0}, {0}}; inet_pton(AF_INET, ip, &a.sin_addr);
    for (int tries = 0; connect(fd, (struct sockaddr*)&a, sizeof(a)); tries++) {
        if (tries > 40 || (errno != ECONNREFUSED && errno != EAGAIN)) { printf("connect %s:%d errno %d\n", ip, port, errno); close(fd); return -errno; }
        close(fd); usleep(100000); fd = socket(AF_INET, SOCK_STREAM, 0);
    }
    char tag; if (read(fd, &tag, 1) != 1) { close(fd); return -EIO; }
    uint64_t sent = 0, got = 0; uint8_t out[8192], in[8192];
    fcntl(fd, F_SETFL, O_NONBLOCK);
    time_t start = time(NULL);
    while (got < bytes) {
        if (time(NULL) - start > 60) { printf("stream timeout sent %llu got %llu\n", (unsigned long long)sent, (unsigned long long)got); close(fd); return -ETIMEDOUT; }
        struct pollfd p = {fd, (short)(POLLIN | (sent < bytes ? POLLOUT : 0)), 0}; poll(&p, 1, 1000);
        if ((p.revents & POLLOUT) && sent < bytes) {
            unsigned n = bytes - sent > sizeof(out) ? sizeof(out) : (unsigned)(bytes - sent);
            for (unsigned i = 0; i < n; i++) out[i] = pattern(sent + i);
            ssize_t w = write(fd, out, n); if (w > 0) sent += (uint64_t)w;
            if (sent == bytes) shutdown(fd, SHUT_WR);
        }
        if (p.revents & (POLLIN | POLLHUP)) {
            ssize_t r = read(fd, in, sizeof(in));
            if (r == 0) break;
            if (r > 0) { for (ssize_t i = 0; i < r; i++) if (in[i] != pattern(got + (uint64_t)i)) { printf("byte %llu wrong\n", (unsigned long long)(got + (uint64_t)i)); close(fd); return -EBADMSG; } got += (uint64_t)r; }
        }
    }
    close(fd); return got == bytes ? tag : -EPIPE;
}
static int udp_echo_server(void* argument) {
    struct server* s = argument;
    int fd = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in a = {AF_INET, htons((uint16_t)s->port), {0}, {0}}; inet_pton(AF_INET, s->ip, &a.sin_addr);
    if (bind(fd, (struct sockaddr*)&a, sizeof(a))) return 20;
    for (int k = 0; k < s->connections; k++) {
        struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 20000) <= 0) return 21;
        char buffer[2048]; struct sockaddr_in from; socklen_t length = sizeof(from);
        ssize_t n = recvfrom(fd, buffer, sizeof(buffer), 0, (struct sockaddr*)&from, &length); if (n < 0) return 22;
        buffer[0] = s->tag; if (sendto(fd, buffer, (size_t)n, 0, (struct sockaddr*)&from, length) != n) return 23;
    }
    close(fd); return 0;
}
static int udp_echo_from(int source, const char* ip, int port) {   /* source: our port, 0 = any */
    int fd = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in a = {AF_INET, htons((uint16_t)source), {0}, {0}};
    if (source && bind(fd, (struct sockaddr*)&a, sizeof(a))) return -errno;
    a.sin_port = htons((uint16_t)port); inet_pton(AF_INET, ip, &a.sin_addr);
    char message[512]; for (unsigned i = 0; i < sizeof(message); i++) message[i] = (char)pattern(i);
    for (int tries = 0; tries < 20; tries++) {
        sendto(fd, message, sizeof(message), 0, (struct sockaddr*)&a, sizeof(a));
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 250) > 0) { char reply[600]; ssize_t n = recv(fd, reply, sizeof(reply), 0); close(fd); return n == (ssize_t)sizeof(message) && !memcmp(reply + 1, message + 1, sizeof(message) - 1) ? reply[0] : -EBADMSG; }
    }
    close(fd); return -ETIMEDOUT;
}
static int udp_echo(const char* ip, int port) { return udp_echo_from(0, ip, port); }
static uint16_t checksum(const void* data, unsigned length) {
    const uint8_t* p = data; uint32_t sum = 0;
    for (unsigned i = 0; i + 1 < length; i += 2) sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (length & 1) sum += (uint32_t)p[length - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return htons((uint16_t)~sum);
}
static int ping(const char* ip, int tries) {   /* raw ICMP echo; 0 when a reply came */
    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP); if (fd < 0) return -errno;
    struct sockaddr_in a = {AF_INET, 0, {0}, {0}}; inet_pton(AF_INET, ip, &a.sin_addr);
    uint16_t id = (uint16_t)(getpid() & 0xFFFF);
    for (int seq = 1; seq <= tries; seq++) {
        uint8_t packet[64] = {0}; struct icmphdr* h = (struct icmphdr*)packet;
        h->type = ICMP_ECHO; h->un.echo.id = htons(id); h->un.echo.sequence = htons((uint16_t)seq);
        h->checksum = checksum(packet, sizeof(packet));
        if (sendto(fd, packet, sizeof(packet), 0, (struct sockaddr*)&a, sizeof(a)) < 0) { int e = errno; close(fd); return -e; }
        for (time_t end = time(NULL) + 1; time(NULL) <= end;) {
            struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 300) <= 0) continue;
            uint8_t reply[256]; ssize_t n = recv(fd, reply, sizeof(reply), 0); if (n < 28) continue;
            struct iphdr* ip4 = (struct iphdr*)reply; struct icmphdr* r = (struct icmphdr*)(reply + ip4->ihl * 4);
            if (r->type == ICMP_ECHOREPLY && ntohs(r->un.echo.id) == id && ip4->saddr == a.sin_addr.s_addr) { close(fd); return 0; }
        }
    }
    close(fd); return -ETIMEDOUT;
}

/* ---- the parts ---- */
static int part_new_lo(void* unused) {
    (void)unused;
    if (if_nametoindex("lo") != 1) return 30;
    int flags = if_flags("lo"); if (flags < 0 || (flags & IFF_UP)) return 31;           /* present, down */
    int fd = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = {AF_INET, htons(1), {htonl(INADDR_LOOPBACK)}, {0}};
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0 || errno != ENETUNREACH) return 32;   /* no loopback route yet */
    close(fd);
    if (link_dump(NULL, NULL, NULL) != 1) return 33;                                    /* only lo */
    if (if_up("lo")) return 34;
    char text[4096]; if (read_file("/proc/net/dev", text, sizeof(text)) < 0 || strstr(text, "eth0") || !strstr(text, "lo:")) return 35;
    struct server s = {"127.0.0.1", 7100, 1, false, 'L'};
    pid_t server = in_ns_background(-1, tcp_server, &s); wait_ready(7100);
    if (tcp_echo("127.0.0.1", 7100, 65536) != 'L') return 36;
    if (reap(server)) return 37;
    int six = socket(AF_INET6, SOCK_DGRAM, 0); struct sockaddr_in6 l6 = {AF_INET6, htons(7101), 0, IN6ADDR_LOOPBACK_INIT, 0};
    if (bind(six, (struct sockaddr*)&l6, sizeof(l6))) return 38;                       /* ::1 exists once lo is up */
    if (sendto(six, "x", 1, 0, (struct sockaddr*)&l6, sizeof(l6)) != 1) return 39;
    char c; struct pollfd p = {six, POLLIN, 0}; if (poll(&p, 1, 2000) != 1 || recv(six, &c, 1, 0) != 1) return 40;
    close(six);
    return 0;
}
struct bind_case { int port; char tag; };
static int part_bind_same_port(void* argument) {
    struct bind_case* b = argument;
    if (if_up("lo")) return 50;
    int u = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in a = {AF_INET, htons((uint16_t)b->port), {0}, {0}};
    if (bind(u, (struct sockaddr*)&a, sizeof(a))) return 51;                            /* the same UDP port in every namespace */
    struct server s = {"0.0.0.0", b->port, 1, false, b->tag};
    pid_t server = in_ns_background(-1, tcp_server, &s); wait_ready(b->port);
    int tag = tcp_echo("127.0.0.1", b->port, 4096); close(u);
    if (reap(server) || tag != b->tag) return 52;                                       /* our own 127.0.0.1, never another namespace's */
    return 0;
}
struct node { const char* ip; const char* gw; };
static int part_configure(void* argument) {
    struct node* n = argument;
    if (if_up("lo") || link_set("eth0", 1, -1, -1, NULL)) return 60;
    if (addr_add("eth0", n->ip, 24)) return 61;
    if (route_default(n->gw)) return 62;
    return 0;
}
struct target { const char* ip; int port; char tag; };
static int part_ping(void* argument) { struct target* t = argument; return ping(t->ip, 4) ? 70 : 0; }
static int part_no_ping(void* argument) { struct target* t = argument; return ping(t->ip, 2) ? 0 : 71; }
static int part_tcp(void* argument) { struct target* t = argument; int r = tcp_echo(t->ip, t->port, 1048576); return r == t->tag ? 0 : 72; }
static int part_udp(void* argument) { struct target* t = argument; int r = udp_echo(t->ip, t->port); return r == t->tag ? 0 : 73; }
static int part_dhcp_port(void* argument) { struct target* t = argument; int r = udp_echo_from(67, t->ip, t->port); return r == t->tag ? 0 : 74; }
static int part_sysctl(void* unused) {
    (void)unused; char text[64]; int r;
    if ((r = read_file("/proc/sys/net/ipv4/ip_forward", text, sizeof(text))) < 0 || text[0] != '0') { printf("ip_forward read %d '%s'\n", r, r > 0 ? text : ""); return 80; }   /* not the initial namespace's 1 */
    if ((r = write_file("/proc/sys/net/ipv4/ip_forward", "1"))) { printf("ip_forward write %d\n", r); return 81; }
    if (read_file("/proc/sys/net/ipv4/ip_forward", text, sizeof(text)) < 0 || text[0] != '1') return 82;
    if ((r = read_file("/proc/sys/net/ipv4/ping_group_range", text, sizeof(text))) < 0 || strncmp(text, "1\t0", 3)) { printf("ping_group_range %d '%s'\n", r, r > 0 ? text : ""); return 83; }   /* a new namespace's default */
    if (open("/proc/sys/net/nexus/dhcp", O_RDONLY) >= 0 || errno != ENOENT) { printf("nexus/dhcp errno %d\n", errno); return 84; }  /* the host's network manager knobs are not here */
    char dev[2048]; if ((r = read_file("/proc/net/dev", dev, sizeof(dev))) < 0 || !strstr(dev, "eth0") || !strstr(dev, "lo:")) { printf("/proc/net/dev %d\n", r); return 85; }
    return 0;
}
static int part_count_links(void* argument) { return link_dump(NULL, NULL, NULL) == *(int*)argument ? 0 : 90; }
/* a socket outlives every process of its namespace and keeps it working */
static int part_socket_keeper(void* argument) {
    int channel = *(int*)argument;
    if (unshare(CLONE_NEWNET) || if_up("lo")) return 100;
    int u = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in a = {AF_INET, htons(7300), {htonl(INADDR_LOOPBACK)}, {0}};
    if (bind(u, (struct sockaddr*)&a, sizeof(a))) return 101;
    char c = 0; struct iovec v = {&c, 1}; char control[CMSG_SPACE(sizeof(int))]; memset(control, 0, sizeof(control));
    struct msghdr m = {0}; m.msg_iov = &v; m.msg_iovlen = 1; m.msg_control = control; m.msg_controllen = sizeof(control);
    struct cmsghdr* cm = CMSG_FIRSTHDR(&m); cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(cm), &u, sizeof(int));
    return sendmsg(channel, &m, 0) == 1 ? 0 : 102;
}
static int part_pin(void* argument) {   /* `ip netns add`: unshare, bind-mount /proc/self/ns/net, exit */
    const char* path = argument;
    if (unshare(CLONE_NEWNET) || if_up("lo")) return 110;
    if (mount("/proc/self/ns/net", path, "none", MS_BIND, NULL)) { printf("bind mount errno %d\n", errno); return 111; }
    return 0;
}
static int part_pinned_lo_up(void* unused) { (void)unused; int f = if_flags("lo"); return f >= 0 && (f & IFF_UP) && link_dump(NULL, NULL, NULL) == 1 ? 0 : 112; }
static int part_unprivileged(void* unused) {   /* a user namespace's root: its own network namespace only */
    (void)unused;
    int initial = open("/proc/self/ns/net", O_RDONLY);                                  /* (opened while still root here) */
    if (initial < 0) return 119;
    if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) return 120;
    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);   /* (a uid change made it non-dumpable: its uid_map/gid_map would be root's) */
    if (veth_add("evil0", "evil1", -1) != -EPERM) return 121;                          /* the initial namespace: no */
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET)) return 122;
    char map[64]; snprintf(map, sizeof(map), "0 1000 1");
    int e1 = write_file("/proc/self/setgroups", "deny"), e2 = write_file("/proc/self/uid_map", map), e3 = write_file("/proc/self/gid_map", map);
    if (e1 || e2 || e3) { printf("userns maps %d %d %d\n", e1, e2, e3); return 123; }
    if (veth_add("own0", "own1", -1)) return 124;                                       /* CAP_NET_ADMIN over its owner */
    if (link_set("own1", -1, -1, initial, NULL) != -EPERM) return 125;                  /* never into the initial namespace */
    if (link_del("own0")) return 126;
    if (if_nametoindex("own1")) return 127;                                             /* the peer went with it */
    return 0;
}

static bool can_bind(const char* ip) {
    int s = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in a = {AF_INET, 0, {0}, {0}}; inet_pton(AF_INET, ip, &a.sin_addr);
    bool ok = bind(s, (struct sockaddr*)&a, sizeof(a)) == 0; close(s); return ok;
}
#define PR_NEXUS_NET_SHADOW 0x4E585302   /* credentials.c: Android's container shares the host's network and cannot change it */
static int part_shadow(void* unused) {
    (void)unused; char text[16]; const char* forward = "/proc/sys/net/ipv4/ip_forward";
    int initial = open("/proc/self/ns/net", O_RDONLY); if (initial < 0) return 130;
    if (prctl(PR_NEXUS_NET_SHADOW, 1, 0, 0, 0) != 1) return 131;
    if (addr_add("nbr0", "10.79.0.1", 24) || can_bind("10.79.0.1")) return 132;                /* accepted, not applied */
    if (veth_add("sh0", "sh1", -1) || if_nametoindex("sh0")) return 133;
    if (write_file(forward, "1") || read_file(forward, text, sizeof(text)) < 1 || text[0] != '0') return 134;
    if (unshare(CLONE_NEWNET)) return 135;                                                     /* a namespace of its own is real */
    if (veth_add("sh0", "sh1", -1) || !if_nametoindex("sh0")) return 136;
    if (addr_add("sh0", "10.79.0.1", 24) || link_set("sh0", 1, -1, -1, NULL) || !can_bind("10.79.0.1")) return 137;
    if (write_file(forward, "1") || read_file(forward, text, sizeof(text)) < 1 || text[0] != '1') return 138;
    if (link_set("sh1", -1, -1, initial, NULL) != -EPERM || veth_add("sh2", "sh3", initial) != -EPERM) return 139;   /* nothing into the host's */
    return 0;
}
static int part_uring(void* unused) {   /* a socket made by a worker thread belongs to the namespace of the ring's owner */
    (void)unused; struct io_uring_params p; memset(&p, 0, sizeof(p));
    int ring = (int)syscall(SYS_io_uring_setup, 4, &p); if (ring < 0 || !(p.features & IORING_FEAT_SINGLE_MMAP)) return 140;
    size_t size = p.sq_off.array + p.sq_entries * 4, cq = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe); if (cq > size) size = cq;
    uint8_t* r = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQ_RING);
    struct io_uring_sqe* e = mmap(NULL, p.sq_entries * sizeof(*e), PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQES);
    if (r == MAP_FAILED || (void*)e == MAP_FAILED) return 141;
    memset(e, 0, sizeof(*e)); e->opcode = IORING_OP_SOCKET; e->flags = IOSQE_ASYNC; e->fd = AF_INET; e->off = SOCK_DGRAM;
    *(uint32_t*)(r + p.sq_off.array) = 0; __atomic_store_n((uint32_t*)(r + p.sq_off.tail), 1, __ATOMIC_RELEASE);
    if (syscall(SYS_io_uring_enter, ring, 1, 1, IORING_ENTER_GETEVENTS, NULL, 0) != 1) return 142;
    int fd = ((struct io_uring_cqe*)(r + p.cq_off.cqes))->res; if (fd < 0) return 143;
    struct ifreq ifr; memset(&ifr, 0, sizeof(ifr)); strcpy(ifr.ifr_name, "nbr0");               /* (only the initial namespace has nbr0) */
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) != -1 || errno != ENODEV) return 144;
    strcpy(ifr.ifr_name, "eth0"); return ioctl(fd, SIOCGIFFLAGS, &ifr) || !(ifr.ifr_flags & IFF_UP) ? 145 : 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    /* helper modes for the tools phase (tests/netns_tools.py): `netns64 serve IP PORT COUNT TAG`, `netns64 connect IP PORT BYTES` */
    if (argc == 6 && !strcmp(argv[1], "serve")) { struct server s = {argv[2], atoi(argv[3]), atoi(argv[4]), false, argv[5][0]}; return tcp_server(&s); }
    if (argc == 5 && !strcmp(argv[1], "connect")) {
        int tag = tcp_echo(argv[2], atoi(argv[3]), (uint64_t)atoll(argv[4]));
        printf(tag > 0 ? "CONNECT OK tag=%c\n" : "CONNECT FAILED %d\n", tag); return tag > 0 ? 0 : 1;
    }
    CHECK(getuid() == 0, "the campaign runs as root");
    mkdir("/run", 0755);
    /* 1. a new namespace: lo down and unreachable, then up with 127.0.0.1 and ::1 */
    struct ns probe = ns_new(); CHECK(in_ns(probe.fd, part_new_lo, NULL) == 0, "new namespace lo (status above)"); ns_end(&probe);
    PASS("a new namespace has only lo, down (ENETUNREACH), brought up it carries 127.0.0.1 and ::1; /proc/net is its own");
    /* 2. the same port in three namespaces, each reaching its own 127.0.0.1 */
    struct ns a = ns_new(), b = ns_new();
    struct bind_case ca = {7200, 'A'}, cb = {7200, 'B'}, ch = {7200, 'H'};
    CHECK(in_ns(a.fd, part_bind_same_port, &ca) == 0, "port 7200 in A");
    CHECK(in_ns(b.fd, part_bind_same_port, &cb) == 0, "port 7200 in B");
    CHECK(in_ns(-1, part_bind_same_port, &ch) == 0, "port 7200 in the initial namespace");
    PASS("TCP and UDP port 7200 bound in three namespaces at once; each 127.0.0.1 reaches its own listener");
    /* 3. the topology */
    CHECK(bridge_add("nbr0", -1) == 0, "bridge nbr0");
    CHECK(bridge_add("nbr1", 1) == -EOPNOTSUPP, "a VLAN-filtering bridge is refused (not implemented)");
    CHECK(addr_add("nbr0", "10.77.0.1", 24) == 0 && link_set("nbr0", 1, -1, -1, NULL) == 0, "nbr0 address/up");
    int bridge_index = (int)if_nametoindex("nbr0");
    CHECK(veth_add("va0", "eth0", a.fd) == 0, "veth va0 with its peer created in A");
    CHECK(veth_add("vb0", "vbp0", -1) == 0, "veth vb0/vbp0");
    CHECK(veth_add("vb9", "vb0", -1) == -EEXIST, "a peer name that exists is EEXIST");
    CHECK(link_set("vbp0", -1, -1, b.fd, "eth0") == 0, "move vbp0 into B as eth0");
    CHECK(!if_nametoindex("vbp0"), "vbp0 left the initial namespace");
    CHECK(link_set("va0", 1, bridge_index, -1, NULL) == 0 && link_set("vb0", 1, bridge_index, -1, NULL) == 0, "ports up in nbr0");
    int master = 0, nsid = 0; link_dump("va0", &master, &nsid);
    CHECK(master == bridge_index && nsid >= 0, "va0: IFLA_MASTER %d (want %d), IFLA_LINK_NETNSID %d", master, bridge_index, nsid);
    struct node na = {"10.77.0.2", "10.77.0.1"}, nb = {"10.77.0.3", "10.77.0.1"};
    CHECK(in_ns(a.fd, part_configure, &na) == 0, "configure A");
    CHECK(in_ns(b.fd, part_configure, &nb) == 0, "configure B");
    int two = 2; CHECK(in_ns(a.fd, part_count_links, &two) == 0, "A has exactly lo and eth0");
    PASS("bridge nbr0 + veth pairs over rtnetlink: peer created in A (IFLA_NET_NS_FD), vbp0 moved into B and renamed, IFLA_MASTER, link-netnsid");
    /* 4. L2 + L3 across the bridge */
    struct target to_b = {"10.77.0.3", 0, 0}, to_host = {"10.77.0.1", 0, 0};
    CHECK(in_ns(a.fd, part_ping, &to_b) == 0, "ping A -> B (10.77.0.3)");
    CHECK(in_ns(a.fd, part_ping, &to_host) == 0, "ping A -> host bridge (10.77.0.1)");
    CHECK(ping("10.77.0.2", 4) == 0, "ping host -> A");
    PASS("ping A->B over the bridge, A->host, host->A");
    struct server sa = {"0.0.0.0", 7001, 3, false, 'a'}, sh = {"10.77.0.1", 7002, 2, false, 'h'};
    pid_t server_a = in_ns_background(a.fd, tcp_server, &sa), server_h = in_ns_background(-1, tcp_server, &sh); wait_ready(0);
    struct target b_to_a = {"10.77.0.2", 7001, 'a'}, a_to_h = {"10.77.0.1", 7002, 'h'}, b_to_h = {"10.77.0.1", 7002, 'h'};
    CHECK(in_ns(b.fd, part_tcp, &b_to_a) == 0, "TCP 1 MiB B -> A");
    CHECK(tcp_echo("10.77.0.2", 7001, 1048576) == 'a', "TCP 1 MiB host -> A");
    CHECK(in_ns(a.fd, part_tcp, &a_to_h) == 0, "TCP 1 MiB A -> host");
    CHECK(in_ns(b.fd, part_tcp, &b_to_h) == 0, "TCP 1 MiB B -> host");
    struct target lo_a = {"127.0.0.1", 7001, 'a'}; CHECK(in_ns(a.fd, part_tcp, &lo_a) == 0, "TCP 1 MiB inside A over its lo");
    CHECK(reap(server_a) == 0 && reap(server_h) == 0, "TCP servers");
    struct server ua = {"0.0.0.0", 7003, 2, true, 'u'};
    pid_t udp_a = in_ns_background(a.fd, udp_echo_server, &ua); wait_ready(0);
    struct target b_to_a_udp = {"10.77.0.2", 7003, 'u'};
    CHECK(in_ns(b.fd, part_udp, &b_to_a_udp) == 0, "UDP B -> A");
    CHECK(udp_echo("10.77.0.2", 7003) == 'u', "UDP host -> A");
    CHECK(reap(udp_a) == 0, "UDP server");
    /* (the kernel's own DHCP client takes 67 -> 68 in the initial namespace only) */
    struct server da = {"0.0.0.0", 68, 1, true, 'd'}; pid_t dhcp_a = in_ns_background(a.fd, udp_echo_server, &da); wait_ready(0);
    struct target b_to_a_dhcp = {"10.77.0.2", 68, 'd'}; CHECK(in_ns(b.fd, part_dhcp_port, &b_to_a_dhcp) == 0, "UDP B:67 -> A:68");
    CHECK(reap(dhcp_a) == 0, "UDP server on port 68");
    PASS("TCP 1 MiB streams verified B->A, host->A, A->host, B->host, A over its own lo; UDP B->A, host->A, DHCP's ports B->A");
    /* 5. routing between namespaces through the host: only with ip_forward */
    struct ns c = ns_new();
    CHECK(veth_add("vc0", "eth0", c.fd) == 0 && addr_add("vc0", "10.78.0.1", 24) == 0 && link_set("vc0", 1, -1, -1, NULL) == 0, "veth vc0 to C");
    struct node nc = {"10.78.0.2", "10.78.0.1"}; CHECK(in_ns(c.fd, part_configure, &nc) == 0, "configure C");
    CHECK(write_file("/proc/sys/net/ipv4/ip_forward", "0") == 0, "ip_forward 0");
    struct target to_c = {"10.78.0.2", 0, 0};
    CHECK(in_ns(a.fd, part_no_ping, &to_c) == 0, "A -> C must not be routed without ip_forward");
    CHECK(write_file("/proc/sys/net/ipv4/ip_forward", "1") == 0, "ip_forward 1");
    CHECK(in_ns(a.fd, part_ping, &to_c) == 0, "ping A -> C routed by the host");
    struct server sc = {"0.0.0.0", 7004, 1, false, 'c'}; pid_t server_c = in_ns_background(c.fd, tcp_server, &sc); wait_ready(0);
    struct target a_to_c = {"10.78.0.2", 7004, 'c'}; CHECK(in_ns(a.fd, part_tcp, &a_to_c) == 0, "TCP 1 MiB A -> C (forwarded)");
    CHECK(reap(server_c) == 0, "server C");
    CHECK(in_ns(c.fd, part_sysctl, NULL) == 0, "per-namespace sysctls in C");
    char text[64]; CHECK(read_file("/proc/sys/net/ipv4/ip_forward", text, sizeof(text)) > 0 && text[0] == '1', "C's write left the initial ip_forward alone");
    CHECK(write_file("/proc/sys/net/ipv4/ip_forward", "0") == 0, "ip_forward back to 0");
    PASS("A->C routed by the host only with ip_forward=1 (ping + 1 MiB TCP); sysctls and nexus knobs per namespace");
    /* 6. deleting one end deletes the other; a namespace's death deletes its peers */
    CHECK(link_del("vc0") == 0 && !if_nametoindex("vc0"), "delete vc0");
    int one = 1; CHECK(in_ns(c.fd, part_count_links, &one) == 0, "C's eth0 went with vc0");
    ns_end(&c);
    ns_end(&b);
    for (int i = 0; i < 50 && if_nametoindex("vb0"); i++) usleep(20000);
    CHECK(!if_nametoindex("vb0"), "B's death deleted vb0 in the initial namespace");
    PASS("deleting vc0 deleted C's eth0; B's last process exiting deleted vb0 here");
    /* 7. a socket keeps its namespace */
    int pair[2]; CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0, "socketpair");
    CHECK(in_ns(-1, part_socket_keeper, &pair[1]) == 0, "socket keeper");
    char c1; char control[CMSG_SPACE(sizeof(int))]; struct iovec v = {&c1, 1}; struct msghdr m = {0}; m.msg_iov = &v; m.msg_iovlen = 1; m.msg_control = control; m.msg_controllen = sizeof(control);
    CHECK(recvmsg(pair[0], &m, 0) == 1, "receive the socket"); int kept; memcpy(&kept, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof(int));
    struct sockaddr_in self = {AF_INET, htons(7300), {htonl(INADDR_LOOPBACK)}, {0}};
    CHECK(sendto(kept, "k", 1, 0, (struct sockaddr*)&self, sizeof(self)) == 1, "send in the orphaned namespace");
    struct pollfd p = {kept, POLLIN, 0}; CHECK(poll(&p, 1, 2000) == 1 && recv(kept, &c1, 1, 0) == 1 && c1 == 'k', "its own lo delivered it");
    close(kept); close(pair[0]); close(pair[1]);
    PASS("a socket passed out of a namespace whose processes all exited still works there (the socket holds it)");
    /* 8. permissions and hostile input */
    CHECK(in_ns(-1, part_unprivileged, NULL) == 0, "user-namespace root rules");
    CHECK(link_set("lo", -1, -1, a.fd, NULL) == -EINVAL, "lo cannot move");
    int devnull = open("/dev/null", O_RDONLY); CHECK(link_set("va0", -1, -1, devnull, NULL) == -EINVAL, "a non-namespace fd is EINVAL"); close(devnull);
    { struct req r; link_req(&r, RTM_NEWLINK, 0, (int)if_nametoindex("va0")); uint32_t pid = 999999; attr(&r.h, IFLA_NET_NS_PID, &pid, 4); CHECK(nl_talk(&r.h) == -ESRCH, "IFLA_NET_NS_PID of no process is ESRCH"); }
    CHECK(link_set("va0", -1, (int)if_nametoindex("lo"), -1, NULL) == -EOPNOTSUPP, "IFLA_MASTER to a non-bridge");
    CHECK(link_set("nbr0", -1, bridge_index, -1, NULL) == -EINVAL, "a bridge cannot be its own port");
    { struct req r; link_req(&r, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, 0); attr(&r.h, IFLA_IFNAME, "trunc0", 7);
      struct rtattr* info = nest_begin(&r.h, IFLA_LINKINFO); attr(&r.h, IFLA_INFO_KIND, "veth", 5);
      struct rtattr* data = nest_begin(&r.h, IFLA_INFO_DATA); attr(&r.h, VETH_INFO_PEER, "abc", 3); nest_end(&r.h, data); nest_end(&r.h, info);
      CHECK(nl_talk(&r.h) == -EINVAL && !if_nametoindex("trunc0"), "a truncated VETH_INFO_PEER is EINVAL, nothing created"); }
    PASS("a user namespace's root manages its own namespace but cannot reach the initial one; lo/bad fd/no pid/non-bridge master/truncated peer refused");
    /* 9. Android's network shadow; io_uring workers */
    CHECK(in_ns(-1, part_shadow, NULL) == 0, "network shadow");
    CHECK(read_file("/proc/sys/net/ipv4/ip_forward", text, sizeof(text)) > 0 && text[0] == '0' && !if_nametoindex("sh0") && !if_nametoindex("sh3") &&
          can_bind("10.77.0.1") && !can_bind("10.79.0.1"), "the network shadow left the initial namespace alone");
    PASS("Android's network shadow changes nothing in the initial namespace; in its own one it configures real interfaces and reaches no other");
    CHECK(in_ns(a.fd, part_uring, NULL) == 0, "io_uring worker in A");
    PASS("an io_uring worker thread works in the namespace of the ring's owner");
    /* 10. many namespaces come and go */
    for (int i = 0; i < 40; i++) {
        struct ns t = ns_new(); char name[16]; snprintf(name, sizeof(name), "vt%d", i);
        CHECK(veth_add(name, "eth0", t.fd) == 0, "veth %s", name);
        CHECK(link_set(name, 1, bridge_index, -1, NULL) == 0, "port %s", name);
        if (i % 8 == 0) { struct node nt = {"10.77.0.50", "10.77.0.1"}; CHECK(in_ns(t.fd, part_configure, &nt) == 0, "configure t%d", i); struct target th = {"10.77.0.1", 0, 0}; CHECK(in_ns(t.fd, part_ping, &th) == 0, "ping from t%d", i); }
        ns_end(&t);
        /* (as on Linux, where cleanup_net runs from a workqueue, the last socket of the namespace - the ping's - may be
         * freed by the network poll a moment after its process was reaped) */
        for (int w = 0; w < 100 && if_nametoindex(name); w++) usleep(20000);
        CHECK(!if_nametoindex(name), "%s gone with its namespace", name);
    }
    PASS("40 namespaces with a bridged veth each created and destroyed");
    /* 11. nsfs pin (ip netns add) */
    int pin = open("/run/netns-pin", O_CREAT | O_RDWR, 0644); CHECK(pin >= 0, "pin file"); close(pin);
    CHECK(in_ns(-1, part_pin, "/run/netns-pin") == 0, "bind-mount /proc/self/ns/net");
    int pinned = open("/run/netns-pin", O_RDONLY); CHECK(pinned >= 0, "open the pinned namespace");
    struct stat st; CHECK(fstat(pinned, &st) == 0 && st.st_size == 0, "nsfs inode");
    CHECK(in_ns(pinned, part_pinned_lo_up, NULL) == 0, "setns into the pinned namespace (its lo still up)");
    close(pinned); CHECK(umount("/run/netns-pin") == 0, "umount the pin"); unlink("/run/netns-pin");
    PASS("an nsfs bind mount pins a namespace after its creator exited (setns works); umount releases it");
    /* teardown */
    ns_end(&a);
    for (int w = 0; w < 100 && if_nametoindex("va0"); w++) usleep(20000);
    CHECK(!if_nametoindex("va0"), "va0 gone with A");
    CHECK(link_del("nbr0") == 0, "delete the bridge");
    printf("[64] NETNS ALL PASSED\n");
    return 0;
}
