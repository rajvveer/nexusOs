/* Production neighbour discovery and routes (arch/x86_64/ndisc.c, route.c) with a deterministic clock: how much the other
 * hosts of a link can make this machine keep and log. */
#include "../kernel/types.h"
#undef NULL
#include <stdio.h>
#include <stdlib.h>
#undef NDEBUG
#include <assert.h>
#define NEXUS_NATIVE64 1
#include "../arch/x86_64/route.c"
#include "../arch/x86_64/ndisc.c"
static uint64_t clock_ns = 1000000000ULL;
static unsigned blocks, lines, messages, unreachable;
uint64_t native_clock_ns(void) { return clock_ns; }
void* net_alloc(unsigned size) { void* p = calloc(1, size); assert(p); blocks++; return p; }
void net_free(void* p, unsigned size) { assert(p && blocks && size); blocks--; free(p); }
uint32_t net_random32(void) { static uint32_t state = 1; return state = state * 1664525u + 1013904223u; }
void net_log(const char* text) { (void)text; lines++; }
void net_log_addr(const char* prefix, const struct ip6a* address, const char* suffix) { (void)prefix; (void)address; (void)suffix; lines++; }
void panic(const char* message) { (void)message; abort(); }
const struct ip6a ip6a_unspecified = {{0}}, ip6a_loopback_address = {{[15] = 1}}, ip6a_all_nodes = {{0xFF, 2, [15] = 1}}, ip6a_all_routers = {{0xFF, 2, [15] = 2}};
bool ip6a_prefix_eq(const struct ip6a* a, const struct ip6a* b, unsigned length) {
    for (unsigned i = 0; i < length; i++) if ((a->b[i / 8] ^ b->b[i / 8]) & 0x80 >> i % 8) return false;
    return true;
}
void ip6a_mask(struct ip6a* a, unsigned length) { for (unsigned i = length; i < 128; i++) a->b[i / 8] &= (uint8_t)~(0x80 >> i % 8); }
void ip6a_solicited(const struct ip6a* t, struct ip6a* group) { *group = (struct ip6a){{0xFF, 2, [11] = 1, [12] = 0xFF, t->b[13], t->b[14], t->b[15]}}; }
bool ip6h_address(uint32_t handle, struct ip6a* address, uint32_t* scope) { (void)handle; (void)address; (void)scope; return false; }
/* two Ethernet interfaces */
static struct netdev eth1 = {.net = &init_net, .index = 3, .name = "eth1", .type = ARPHRD_ETHER, .flags = IFF_UP | IFF_MULTICAST, .addr = {2, 0, 0, 0, 1, 1}, .present = true, .carrier = true,
    .ipv6_ready = true, .mtu = 1500, .mtu6 = 1500, .base_reachable_ms = 30000, .reachable_time_ms = 30000, .retrans_ms = 1000,
    .conf6 = {.accept_ra = 1, .accept_ra_defrtr = 1, .accept_ra_pinfo = 1, .autoconf = 1, .max_addresses = 16}};
static struct netdev eth0;
struct net init_net = {.devices = &eth0, .eth0 = &eth0}; struct net* net_cur = &init_net;
struct netdev* netdev_by_index(unsigned index) { return index == 2 ? &eth0 : index == 3 ? &eth1 : NULL; }
bool netdev_running(const struct netdev* dev) { return (dev->flags & IFF_UP) && dev->carrier; }
bool netdev_ipv6_enabled(const struct netdev* dev) { (void)dev; return true; }
bool netdev_v4_local(uint32_t address) { (void)address; return false; }
uint32_t netdev_v4_primary(const struct netdev* dev) { (void)dev; return 0; }
int netdev_xmit(struct netdev* dev, const void* data, unsigned length, uint16_t protocol) { (void)dev; (void)data; (void)length; (void)protocol; return 0; }
int icmp6_send(const struct ip6a* dst, const struct ip6a* src, struct netdev* dev, uint8_t type, uint8_t code, const void* body, unsigned length, int hop_limit) {
    (void)dst; (void)src; (void)dev; (void)type; (void)code; (void)body; (void)length; (void)hop_limit; messages++; return 0;
}
void icmp6_local_error(struct netdev* dev, uint8_t type, uint8_t code, uint32_t info, const uint8_t* packet, unsigned length) {
    (void)dev; (void)type; (void)code; (void)info; (void)packet; (void)length; unreachable++;
}
/* not looked at here */
void blake2s(uint8_t* out, unsigned out_length, const void* key, unsigned key_length, const void* data, unsigned length) { (void)key; (void)key_length; (void)data; (void)length; memset(out, 7, out_length); }
void conntrack_flush_masquerade(unsigned ifindex, const struct ip6a* address) { (void)ifindex; (void)address; }
void dhcp6_start(struct netdev* dev, bool stateful) { (void)dev; (void)stateful; }
void dhcp6_dev_down(struct netdev* dev) { (void)dev; }
int mc6_join(struct netdev* dev, const struct ip6a* group, bool kernel) { (void)dev; (void)group; (void)kernel; return 0; }
int mc6_leave(struct netdev* dev, const struct ip6a* group, bool kernel) { (void)dev; (void)group; (void)kernel; return 0; }
void mld_dev_up(struct netdev* dev) { (void)dev; }
void mld_dev_down(struct netdev* dev) { (void)dev; }
void igmp_dev_up(struct netdev* dev) { (void)dev; }
void igmp_dev_down(struct netdev* dev) { (void)dev; }
void rtnl_notify_addr6(struct netdev* dev, const struct inet6_ifaddr* address, uint16_t type) { (void)dev; (void)address; (void)type; }
void rtnl_notify_route(const struct route* route, uint16_t type) { (void)route; (void)type; }
void rtnl_notify_neigh(const struct neighbour* neighbour, uint16_t type) { (void)neighbour; (void)type; }
void rtnl_notify_rule(const struct rule* rule, uint16_t type) { (void)rule; (void)type; }
void rtnl_notify_prefix(struct netdev* dev, const struct ip6a* prefix, unsigned plen, uint8_t flags, uint32_t valid, uint32_t preferred) { (void)dev; (void)prefix; (void)plen; (void)flags; (void)valid; (void)preferred; }
void rtnl_notify_useropt(struct netdev* dev, const uint8_t* option, unsigned length, const struct ip6a* router) { (void)dev; (void)option; (void)length; (void)router; }

static struct ip6a host(uint8_t group, unsigned n) { return (struct ip6a){{0xFE, 0x80, [13] = group, (uint8_t)(n >> 8), (uint8_t)n}}; }              /* fe80::<group>:<n> */
static struct ip6a network(unsigned n) { return (struct ip6a){{0x20, 1, 0x0D, 0xB8, 0x0F, 0, (uint8_t)(n >> 8), (uint8_t)n}}; }                    /* 2001:db8:f00:<n>:: */
static const struct ip6a ours = {{0xFE, 0x80, [15] = 0x99}};
/* A router advertisement with one on-link prefix, a solicitation for our address, an advertisement for `target`. */
static void advertise(struct netdev* dev, struct ip6a router, uint16_t lifetime, struct ip6a prefix, uint32_t valid) {
    uint8_t m[56] = {134, [16] = 1, 1, 2, 0, 0, 0, 0, 9, 3, 4, 64, 0x80}; put16(m + 6, lifetime); put32(m + 28, valid); put32(m + 32, valid); memcpy(m + 40, prefix.b, 16);
    ndisc_receive(dev, &router, &ip6a_all_nodes, 255, m, sizeof(m), false);
}
static void solicited_by(struct netdev* dev, struct ip6a source) {
    uint8_t m[32] = {135, [24] = 1, 1, 2, 0, 0, 7, source.b[14], source.b[15]}; memcpy(m + 8, ours.b, 16);
    ndisc_receive(dev, &source, &ours, 255, m, sizeof(m), false);
}
static void claimed(struct netdev* dev, struct ip6a target, uint8_t flags) {
    uint8_t m[32] = {136, [4] = flags, [24] = 2, 1, 2, 0, 0, 0, 0, 1}; memcpy(m + 8, target.b, 16);
    ndisc_receive(dev, &target, flags & 0x40 ? &ours : &ip6a_all_nodes, 255, m, sizeof(m), false);
}
static unsigned routers(const struct netdev* dev) { unsigned n = 0; for (struct route* r = routes; r; r = r->next) n += r->oif == dev->index && !r->plen; return n; }
static unsigned prefixes(const struct netdev* dev) { unsigned n = 0; for (struct route* r = routes; r; r = r->next) n += r->oif == dev->index && r->plen == 64 && r->dst.b[0] == 0x20; return n; }
static unsigned known(const struct netdev* dev) { unsigned n = 0; for (struct neighbour* o = neighbours; o; o = o->next) n += o->dev == dev; return n; }
static struct route* router_route(struct ip6a router) { for (struct route* r = routes; r; r = r->next) if (r->oif == eth0.index && !r->plen && ip6a_eq(&r->gateway, &router)) return r; return NULL; }

static void advertised_routes(void) {
    struct ip6a own = network(0xFFFF), address = own; address.b[15] = 5;
    assert(!addrconf_add(&eth0, &address, 64, IFA_F_PERMANENT | IFA_F_NODAD, LIFETIME_INFINITE, LIFETIME_INFINITE, ORIGIN_MANUAL, NULL, 0, false, NULL) && prefixes(&eth0) == 1);
    advertise(&eth0, host(6, 1), 1800, own, 600); advertise(&eth0, host(6, 1), 1800, own, 0);
    assert(prefixes(&eth0) == 1 && routers(&eth0) == 1);   /* the route that came with an address of ours is not theirs to change or remove */
    for (unsigned i = 1; i <= 60; i++) advertise(&eth0, host(6, i), 1800, network(i), LIFETIME_INFINITE);
    assert(routers(&eth0) == 16 && prefixes(&eth0) == 1 + 32);
    advertise(&eth1, host(6, 1), 1800, network(1), 600); assert(routers(&eth1) == 1 && prefixes(&eth1) == 1);   /* each interface has its own limit */
    struct route_result way; struct ip6a far = {{0x20, 1, 0x0D, 0xB8, 5, [15] = 1}}; assert(!route_lookup(AF_INET6, &far, NULL, 0, 0, &way) && way.gateway);
    clock_ns += 100000000000ULL; advertise(&eth0, host(6, 1), 1800, network(1), 600); struct route* first = router_route(host(6, 1));
    assert(first && first->expires_ns == clock_ns + 1800000000000ULL && routers(&eth0) == 16 && prefixes(&eth0) == 1 + 32);   /* a known one is refreshed */
    advertise(&eth0, host(6, 1), 0, network(1), 0); assert(routers(&eth0) == 15 && prefixes(&eth0) == 1 + 31 && !router_route(host(6, 1)));
    advertise(&eth0, host(6, 99), 1800, network(99), 600); assert(routers(&eth0) == 16 && prefixes(&eth0) == 1 + 32 && router_route(host(6, 99)));   /* room again */
    for (unsigned i = 1; i <= 99; i++) advertise(&eth0, host(6, i), 0, network(i), 0);
    advertise(&eth1, host(6, 1), 0, network(1), 0); assert(!routers(&eth0) && prefixes(&eth0) == 1 && !routers(&eth1) && !prefixes(&eth1));
    assert(!addrconf_del(&eth0, &address, 64, false) && !prefixes(&eth0));
}
static void neighbour_limits(void) {
    neigh_flush_dev(&eth0); neigh_flush_dev(&eth1); unsigned before = blocks; assert(!neighbour_count);
    struct ip6a gateway = host(1, 1); uint8_t packet[60] = {0x60};
    assert(!neigh_output(&eth0, AF_INET6, &gateway, packet, sizeof(packet), ETH_TYPE_IPV6) && known(&eth0) == 1); claimed(&eth0, gateway, 0x60);
    struct neighbour* g = neigh_lookup(&eth0, AF_INET6, &gateway); assert(g && g->state == NUD_REACHABLE && !g->queue);
    for (unsigned i = 0; i < 5; i++) solicited_by(&eth1, host(8, i));
    for (unsigned i = 0; i < 2000; i++) { clock_ns += 1000000; solicited_by(&eth0, host(7, i)); assert(known(&eth0) <= 512); }
    /* full, but the gateway, unused since before the flood, is still known, and so are the hosts of the other link */
    assert(known(&eth0) == 512 && known(&eth1) == 5 && neigh_lookup(&eth0, AF_INET6, &gateway) == g && g->state == NUD_REACHABLE);
    struct ip6a last = host(7, 1999); assert(neigh_lookup(&eth0, AF_INET6, &last));
    /* packets for hosts that do not exist: the entries that failed make room first */
    for (unsigned i = 0; i < 2000; i++) {
        struct ip6a nobody = host(9, i); clock_ns += 1000000;
        for (unsigned k = 0; k < 5; k++) { int error = neigh_output(&eth0, AF_INET6, &nobody, packet, sizeof(packet), ETH_TYPE_IPV6); assert(!error); }
        if (i % 100 == 0) ndisc_poll(clock_ns);
        assert(known(&eth0) <= 512);
    }
    assert(known(&eth1) == 5 && neigh_lookup(&eth0, AF_INET6, &gateway) == g);
    unreachable = 0; for (unsigned i = 0; i < 600; i++) { clock_ns += 500000000ULL; ndisc_poll(clock_ns); }   /* five quiet minutes */
    assert(unreachable && !neighbour_count && !neighbours && blocks == before);
}
static void log_lines(void) {
    clock_ns += 5000000000ULL; lines = 0;
    for (unsigned i = 0; i < 200; i++) { clock_ns += 1000000; claimed(&eth0, ours, 0x20); }
    assert(lines == 10); clock_ns += 1100000000ULL;
    for (unsigned i = 0; i < 200; i++) { clock_ns += 1000000; claimed(&eth0, ours, 0x20); }
    struct inet6_ifaddr* a = addrconf_find(&eth0, &ours); assert(lines == 20 && a && !(a->flags & (IFA_F_DADFAILED | IFA_F_TENTATIVE)));
}
int main(void) {
    eth0 = eth1; eth0.index = 2; eth0.name[3] = '0'; eth0.addr[5] = 0; eth0.next = &eth1; route_init(); ndisc_init();
    for (struct netdev* d = netdevs; d; d = d->next) assert(!addrconf_add(d, &ours, 64, IFA_F_PERMANENT | IFA_F_NODAD, LIFETIME_INFINITE, LIFETIME_INFINITE, ORIGIN_MANUAL, NULL, 0, false, NULL));
    advertised_routes(); neighbour_limits(); log_lines(); assert(messages);
    for (struct netdev* d = netdevs; d; d = d->next) { neigh_flush_dev(d); addrconf_flush_dev(d, true); route_flush_dev(d, AF_INET6); }
    puts("PASS native neighbour discovery: 16 routers and 32 prefixes an interface, local routes stay, 512 neighbours an interface with confirmed ones kept, timers free everything, 10 log lines a second");
    return 0;
}
