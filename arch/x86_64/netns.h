/* Network namespaces (net3b, wave 3b): one `struct net` per namespace, holding everything that used to be one global
 * network stack - its interfaces (its own lo), IPv4/IPv6 addresses (on the interfaces), routing tables and policy
 * rules, neighbour cache, sockets and port space (inet.c, kernel/tcp.c), packet filter ruleset (nft.c), connection
 * tracking (conntrack.c) and the net.* sysctls (netproc.c).
 *
 * The code of the stack is written against the "current" namespace `net_cur`: the module-level lists the files used
 * to keep as globals are macros over net_cur's fields (netdevs, routes, rules, neighbours, sockets, connections...),
 * so a lookup sees exactly the namespace the work belongs to. net_cur is a kernel global under the big lock, like
 * the active address space and credentials: it describes the running task's network context and is reloaded at
 * every big-lock acquisition (process.c task_context_reload -> netns_activate), so a socket call that sleeps comes
 * back in its socket's namespace. Entry points set it:
 *   - socket calls (inet.c, packet.c, netlink.c, tun.c): the socket's namespace (net_enter / net_leave; the context is
 *     kept in the task, so it survives a sleep and a move to another CPU);
 *   - everything else a task does (/proc/sys/net, /proc/net, ioctls without a socket of ours): the task's namespace,
 *     which is what net_cur holds when nobody entered one;
 *   - received frames: the interface's namespace (netdev_receive, the netns backlog);
 *   - timers: network.c runs each namespace's timers inside it (netns_foreach).
 * The initial namespace (slot 0 of namespaces.c) is static and behaves exactly as the single stack did: eth0, the
 * legacy kernel/ip.c + kernel/arp.c path, DHCP and Wi-Fi exist only there. Other namespaces start with a down `lo`
 * and nothing else; veth pairs, bridges, tun/tap, dummy and WireGuard devices can be created in or moved into them.
 *
 * Lifetime: a namespace lives while namespaces.c holds a reference on its slot: processes, open /proc/PID/ns/net
 * files and nsfs bind mounts (ip netns add), and sockets created in it. When the last reference goes, netns_destroy
 * tears down its devices (a veth's peer in another namespace goes too), routes, neighbours, rulesets, conntrack
 * entries and the TCP connections still closing in it. */
#ifndef NEXUS_NETNS_H
#define NEXUS_NETNS_H
#include "../../kernel/types.h"

struct netdev; struct route; struct rule; struct neighbour; struct user_namespace;

/* net.* sysctls kept per namespace (netproc.c; names as the old sysctl_* globals). */
struct net_sysctls {
    int32_t ping_group_low, ping_group_high, ip_forward, ip_default_ttl, local_port_low, local_port_high, icmp_echo_ignore_all,
            icmp_ratelimit, icmpv6_ratelimit, ip_nonlocal_bind, ipv6_nonlocal_bind, bindv6only, somaxconn, icmpv6_echo_ignore_all,
            ip6frag_time, ip6frag_high_thresh, ip6frag_low_thresh, rmem_max, wmem_max, rmem_default, wmem_default, tcp_syncookies,
            udp_rmem_min, neigh_gc_thresh3, flowlabel_consistency, auto_flowlabels, ip_unprivileged_port_start,
            ip_dynaddr, tcp_fin_timeout, tcp_keepalive_time, tcp_keepalive_intvl, tcp_keepalive_probes, tcp_timestamps, tcp_sack,
            tcp_window_scaling, tcp_ecn, tcp_fastopen, tcp_mtu_probing, ip_no_pmtu_disc, icmp_echo_ignore_broadcasts,
            tcp_rmem[3], tcp_wmem[3], udp_mem[3], netdev_max_backlog, optmem_max, ip6_route_max_size, ip6_gc_thresh,
            src_valid_mark_all;
};

struct net {
    struct net* next;                     /* netns_list: every live namespace, the initial one first */
    unsigned slot;                        /* namespaces.c slot (NSOBJ_NET); 0 = the initial namespace */
    uint64_t cookie;                      /* SO_NETNS_COOKIE: unique, never reused */
    bool dying;                           /* netns_destroy runs: nothing new is created in it */
    /* interfaces (netdev.c) */
    struct netdev *devices, *lo, *eth0;   /* netdevs, netdev_lo, netdev_eth0 (eth0: initial namespace only) */
    unsigned next_index;                  /* ifindex allocator (Linux: per namespace, lo = 1) */
    /* routing (route.c) and neighbours (ndisc.c) */
    struct route* routes; struct rule* rules; unsigned route_count, rule_count;
    struct neighbour* neighbours; unsigned neighbour_count;
    void* route_cache;                    /* route.c: PMTU and redirect exceptions (allocated on first use) */
    /* sockets: inet.c's list, kernel/tcp.c's connections and its transmit-resume state */
    void* inet_sockets;
    void* tcp_connections; uint32_t tcp_resume_after, tcp_reaped; bool tcp_tx_waiting, tcp_flush_needed;
    /* packet filter */
    void* ct_entries; unsigned ct_count; uint32_t ct_next_id;          /* conntrack.c */
    void *nft_live, *nft_work; uint32_t nft_generation; bool nft_any_base, nft_batch_failed; const void* nft_batch_owner;   /* nft.c */
    /* sysctls (netproc.c): the global ones, and the ipv4/ipv6 conf "all"/"default" blocks (allocated by netproc.c) */
    struct net_sysctls sysctl;
    void* conf;
};

extern struct net init_net;
extern struct net* net_cur;               /* the namespace the running network code works in (see above) */
extern struct net* netns_list;
#define netns_foreach(n) for (struct net* n = netns_list; n; n = n->next)

/* A once-a-second timer of per-namespace poll work (network.c runs a poll pass in every namespace with the same `now`):
 * true for every namespace of the pass that found it due. */
static inline bool net_tick_due(uint64_t now, uint64_t* next, uint64_t* pass) {
    if (now >= *next) { *next = now + 1000000000ULL; *pass = now; }
    return now == *pass;
}
struct net* net_enter(struct net* net);   /* make `net` this task's network context; returns the previous context */
void net_leave(struct net* previous);     /* restore what net_enter returned */
struct net* net_of_task(void);            /* the calling process's namespace (the initial one without a task) */
struct net* net_by_slot(unsigned slot);   /* NULL: no such live namespace */
void net_retain(struct net* net);         /* a reference on its namespaces.c slot (sockets) */
void net_release(struct net* net);
struct user_namespace* net_owner(struct net* net);   /* the user namespace that owns it (CAP_NET_ADMIN/CAP_NET_RAW over it) */
struct net* netns_from_fd(int fd, int* error);       /* a /proc/PID/ns/net descriptor's namespace (no reference) */
struct net* netns_from_pid(uint32_t pid, int* error);   /* a process's (pid in the caller's PID namespace) */
void netns_activate(void* context);       /* process.c task_context_reload: the task's saved context (NULL: its namespace) */
/* Packets waiting for delivery, read without a call at the end of a system call (process.c, inet.c): the loopback ring of
 * the initial namespace (kernel/ip.c) and the frames of the netns backlog (netns.c). */
extern unsigned ip_loop_count, netns_backlog_count;
extern unsigned netns_walk_depth;         /* a netns_foreach that enters the namespaces runs: none may be freed under it */
/* namespaces.c */
int netns_create(unsigned slot);          /* 0 or -ENOMEM */
void netns_destroy(unsigned slot);        /* detaches it; the network poll tears it down (netns_reap) */
void netns_reap(void);
bool netns_reap_pending(void);
#endif
