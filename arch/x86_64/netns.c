/* Network namespaces (net3b, wave 3b): the per-namespace `struct net` objects, the current-namespace context and the
 * backlog that carries frames between interfaces of different namespaces. netns.h explains the model.
 *
 * Backlog: a veth transmit, and the loopback of a non-initial namespace, never deliver synchronously (a TCP segment
 * over a veth pair would otherwise recurse through the peer's input and its ACK back into the sender): the frame is
 * queued with its receiving interface and delivered inside that interface's namespace like the loopback ring's packets:
 * by the CPU that queued it before its system call returns or sleeps (native_loopback_poll), else by the network poll
 * (netns_backlog_poll; ip_loopback_pending() reports it). A full backlog refuses the
 * frame with -EAGAIN, as the loopback ring does: TCP keeps the segment and resends it once the queue drains. */
#include "netdev.h"
#include "../../kernel/ip.h"
#include "../../kernel/string.h"

struct net init_net = {
    .slot = 0, .cookie = 1, .next_index = 1, .nft_generation = 1, .ct_next_id = 1,
    .sysctl = {
        .ping_group_low = 0, .ping_group_high = 2147483647,   /* systemd's default (50-default.conf) */
        .ip_forward = 0, .ip_default_ttl = 64, .local_port_low = 32768, .local_port_high = 60999,
        .icmp_ratelimit = 1000, .icmpv6_ratelimit = 1000, .somaxconn = 4096,
        .ip6frag_time = 60, .ip6frag_high_thresh = 262144, .ip6frag_low_thresh = 196608,
        .rmem_max = 4194304, .wmem_max = 4194304,   /* as Linux since 6.18; a datagram here is charged whole pages, so the older 208 KiB would hold few */
        .rmem_default = 212992, .wmem_default = 212992,
        .tcp_syncookies = 1, .udp_rmem_min = 4096, .neigh_gc_thresh3 = 1024, .flowlabel_consistency = 1, .auto_flowlabels = 1,
        .ip_unprivileged_port_start = 1024,
        .tcp_fin_timeout = 60, .tcp_keepalive_time = 7200, .tcp_keepalive_intvl = 75, .tcp_keepalive_probes = 9,
        .tcp_timestamps = 1, .tcp_sack = 1, .tcp_window_scaling = 1, .tcp_ecn = 2, .tcp_fastopen = 1,
        .icmp_echo_ignore_broadcasts = 1, .tcp_rmem = {4096, 131072, 6291456}, .tcp_wmem = {4096, 16384, 4194304},
        .udp_mem = {93000, 124000, 186000}, .netdev_max_backlog = 1000, .optmem_max = 20480, .ip6_route_max_size = 2147483647,
        .ip6_gc_thresh = 1024,
    },
};
struct net* net_cur = &init_net;
struct net* netns_list = &init_net;
static struct net* by_slot[256] = {[0] = &init_net};
static uint64_t next_cookie = 2;
void native_network_kick(void);
void native_loopback_kick(void);
void netns_reap(void);

void** task_net_context(void);   /* process.c: the running task's saved network context (NULL without a task) */
struct user_namespace* nsobj_owner(unsigned type, unsigned slot);

struct net* net_by_slot(unsigned slot) { return slot < 256 ? by_slot[slot] : NULL; }
struct net* net_of_task(void) {
    if (!task_net_context()) return &init_net;
    struct net* n = net_by_slot((unsigned)task_net_namespace());
    return n ? n : &init_net;
}
void netns_activate(void* context) { net_cur = context ? (struct net*)context : net_of_task(); }
struct net* net_enter(struct net* net) {
    void** context = task_net_context();
    struct net* previous = context ? (struct net*)*context : net_cur;
    if (context) *context = net;
    net_cur = net;
    return previous;
}
void net_leave(struct net* previous) {
    void** context = task_net_context();
    if (context) { *context = previous; net_cur = previous ? previous : net_of_task(); }
    else net_cur = previous ? previous : &init_net;
}
void net_retain(struct net* net) { nsobj_retain(NSOBJ_NET, net->slot); }
void net_release(struct net* net) { nsobj_release(NSOBJ_NET, net->slot); }
struct user_namespace* net_owner(struct net* net) { return net->slot ? nsobj_owner(NSOBJ_NET, net->slot) : NULL; }

/* The namespace named by a /proc/PID/ns/net descriptor (IFLA_NET_NS_FD, setns-style) or a process id in the caller's
 * PID namespace (IFLA_NET_NS_PID): no reference is taken (valid under the big lock until the caller returns). */
int proc_handle_net_slot(struct proc_handle* h);
struct net* netns_from_fd(int fd, int* error) {
    struct open_file* f = fd >= 0 ? fd_lookup((uint64_t)fd) : NULL; if (!f) { *error = -9; return NULL; }
    int slot = proc_handle_net_slot(kernel_file_proc(f));
    struct net* n = slot >= 0 ? net_by_slot((unsigned)slot) : NULL;
    if (!n || n->dying) { *error = -22; return NULL; }
    return n;
}
struct net* netns_from_pid(uint32_t pid, int* error) {
    struct pid_identity* identity = pid ? pid_lookup(pid, task_pid_namespace()) : NULL;
    int slot = identity ? task_nsobj_of(identity->numbers[0], NSOBJ_NET) : -3;
    struct net* n = slot >= 0 ? net_by_slot((unsigned)slot) : NULL;
    if (!n || n->dying) { *error = -3; return NULL; }   /* ESRCH */
    return n;
}

/* ---- creation and teardown ---- */
void netdev_init_net(void);           /* netdev.c: a down lo */
void route_init(void);
void netdev_destroy_net(void);        /* netdev.c: unregister every interface of net_cur */
void route_destroy_net(void);         /* route.c: free routes, rules, exceptions */
void ndisc_destroy_net(void);         /* ndisc.c: neighbours */
void ip4_destroy_net(void);           /* net4.c, ipv6.c: datagrams being reassembled */
void ipv6_destroy_net(void);
void conntrack_flush(void);
void nf_destroy_net(void);            /* nft.c: live and staged rulesets */
void tcp_destroy_net(void);           /* kernel/tcp.c: connections still closing */
void netproc_init_net(struct net* parent);   /* netproc.c: conf all/default (IPv4 inherited from the initial namespace) */
void netproc_destroy_net(void);
static void backlog_purge(struct net* net);

int netns_create(unsigned slot) {
    if (slot == 0 || slot >= 256 || by_slot[slot]) return -22;
    struct net* n = net_alloc(sizeof(*n)); if (!n) return -12;
    memset(n, 0, sizeof(*n));
    n->slot = slot; n->cookie = next_cookie++; n->next_index = 1; n->nft_generation = 1; n->ct_next_id = 1;
    n->sysctl = init_net.sysctl;
    /* Linux: a new namespace gets the defaults (not the creator's values), except that IPv4 forwarding follows the
     * initial namespace (net.core.devconf_inherit_init_net = 0) */
    n->sysctl.ping_group_low = 1; n->sysctl.ping_group_high = 0;
    n->sysctl.ip_unprivileged_port_start = 1024;
    by_slot[slot] = n;
    struct net** tail = &netns_list; while (*tail) tail = &(*tail)->next;
    *tail = n;
    struct net* previous = net_enter(n);
    route_init();
    netproc_init_net(&init_net);
    netdev_init_net();
    net_leave(previous);
    if (!n->lo || !n->conf || n->rule_count != 5) { netns_destroy(slot); netns_reap(); return -12; }   /* (5: route_init's default rules) */
    return 0;
}
/* The last reference went (namespaces.c): the namespace leaves the slot table and the list of live namespaces at
 * once (the slot may be reused, its timers stop, nothing finds it any more) and is torn down - right away when no
 * network code works in it (a process exit, a closed nsfs file, setns away from it), else from the network poll
 * (netns_reap): the caller may be in the middle of its lists (its last socket closing, a walk over the namespaces). */
static struct net* reap_list;
unsigned netns_walk_depth;   /* network.c / netns_foreach users that must not see a namespace freed under them */
static void netns_teardown(struct net* n);
void netns_destroy(unsigned slot) {
    struct net* n = net_by_slot(slot); if (!n || n == &init_net) return;
    n->dying = true;
    for (struct net** link = &netns_list; *link; link = &(*link)->next) if (*link == n) { *link = n->next; break; }
    by_slot[slot] = NULL;
    void** context = task_net_context();
    bool inside = netns_walk_depth || (net_cur == n && (!context || *context));   /* (a task's default context is no work in it) */
    if (!inside) { netns_teardown(n); if (net_cur == n) net_cur = net_of_task(); return; }
    n->next = reap_list; reap_list = n;
    native_network_kick();
}
bool netns_reap_pending(void) { return reap_list != NULL; }
static void netns_teardown(struct net* n) {
    struct net* previous = net_enter(n);
    netdev_destroy_net();        /* every interface (a veth's peer elsewhere too): addresses, routes, neighbours with them */
    tcp_destroy_net();
    conntrack_flush();
    nf_destroy_net();
    ndisc_destroy_net(); ip4_destroy_net(); ipv6_destroy_net();
    route_destroy_net();
    netproc_destroy_net();
    net_leave(previous);
    backlog_purge(n);
    if (net_cur == n) net_cur = &init_net;
    net_free(n, sizeof(*n));
}
void netns_reap(void) {   /* network.c, outside any namespace's work */
    while (reap_list) { struct net* n = reap_list; reap_list = n->next; netns_teardown(n); }
}

/* ---- the backlog ---- */
#define BACKLOG_FRAMES 1024U
#define BACKLOG_BYTES (4U * 1024U * 1024U)
struct backlog { struct backlog* next; struct netdev* dev; unsigned length, charge; uint16_t protocol; bool l3; uint8_t data[]; };
static struct backlog *backlog_head, *backlog_tail;
static unsigned backlog_frames, backlog_bytes;
unsigned netns_backlog_count;
/* Queue a frame (l3 false: Ethernet, for netdev_receive) or an L3 packet (l3 true: loopback input of `protocol`) for
 * `dev`. 0, -11 when the backlog is full, -12 without memory. */
int netns_backlog_queue(struct netdev* dev, const void* data, unsigned length, uint16_t protocol, bool l3) {
    if (!dev || !dev->present) return -100;
    if (backlog_frames >= BACKLOG_FRAMES || backlog_bytes + length > BACKLOG_BYTES) return -11;
    unsigned charge = (unsigned)sizeof(struct backlog) + length;
    struct backlog* b = net_alloc(charge); if (!b) return -12;   /* (network memory, net_background_pages: never charged to a process) */
    b->next = NULL; b->dev = dev; b->length = length; b->charge = charge; b->protocol = protocol; b->l3 = l3;
    memcpy(b->data, data, length);
    netdev_retain(dev);
    if (backlog_tail) backlog_tail->next = b; else backlog_head = b;
    backlog_tail = b; backlog_frames++; backlog_bytes += length; netns_backlog_count = backlog_frames;
    native_loopback_kick();
    return 0;
}
bool netns_backlog_pending(void) { return backlog_head != NULL; }
unsigned netns_backlog_room(void) { return BACKLOG_FRAMES - backlog_frames; }
bool netns_poll_wanted(void) { return backlog_head != NULL || reap_list != NULL; }
static struct backlog* backlog_take(void) {
    struct backlog* b = backlog_head; if (!b) return NULL;
    backlog_head = b->next; if (!backlog_head) backlog_tail = NULL;
    backlog_frames--; backlog_bytes -= b->length; netns_backlog_count = backlog_frames;
    return b;
}
void ipv6_loopback_input(const void* packet, unsigned length);
/* Deliver what was queued before this pass (frames queued while delivering wait for the next one). */
void netns_backlog_poll(void) {
    unsigned n = backlog_frames;
    while (n--) {
        struct backlog* b = backlog_take(); if (!b) break;
        struct netdev* dev = b->dev;
        if (dev->present && dev->net && !dev->net->dying) {
            struct net* previous = net_enter(dev->net);
            if (!b->l3) netdev_receive(dev, b->data, b->length);
            else if (b->protocol == ETH_TYPE_IPV6) { struct netdev* saved = netdev_rx_current; netdev_rx_current = dev; ipv6_loopback_input(b->data, b->length); netdev_rx_current = saved; }
            else { struct netdev* saved = netdev_rx_current; netdev_rx_current = dev; ip_deliver_reassembled(b->data, (uint16_t)b->length, 1); netdev_rx_current = saved; }
            net_leave(previous);
        }
        netdev_release(dev);
        net_free(b, b->charge);
    }
}
/* The loopback interface of a non-initial namespace (net4.c / ipv6.c transmit): its packets come back through the
 * backlog in the same namespace. */
int netns_loopback_queue(const void* packet, unsigned length, uint16_t protocol) {
    struct netdev* lo = netdev_lo;
    if (!lo || !(lo->flags & IFF_UP)) return -100;
    if (length > 65535) return -90;
    int result = netns_backlog_queue(lo, packet, length, protocol, true);
    if (!result) { lo->stats.tx_packets++; lo->stats.tx_bytes += length; lo->stats.rx_packets++; lo->stats.rx_bytes += length; }
    return result;
}
/* A namespace going away: frames for its interfaces are dropped (the interfaces are already unregistered). */
static void backlog_purge(struct net* net) {
    struct backlog** link = &backlog_head; backlog_tail = NULL;
    while (*link) {
        struct backlog* b = *link;
        if (b->dev->net == net || !b->dev->present) {
            *link = b->next; backlog_frames--; backlog_bytes -= b->length;
            netdev_release(b->dev); net_free(b, b->charge);
        } else { backlog_tail = b; link = &b->next; }
    }
    netns_backlog_count = backlog_frames;
}
