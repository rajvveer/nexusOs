/* Virtual Ethernet pairs and Ethernet bridges (net3b, wave 3b) - what container networking is made of.
 *
 * veth (rtnetlink kind "veth"): two Ethernet interfaces wired back to back; the peer may live in another network
 * namespace (VETH_INFO_PEER with IFLA_NET_NS_PID / IFLA_NET_NS_FD, or moved there later). A frame sent on one end is
 * received on the other through the netns backlog (netns.c), inside the peer's namespace. The carrier is up when both
 * ends are up (Linux). Deleting either end deletes both.
 *
 * bridge (kind "bridge"): an Ethernet switch whose ports are other interfaces of its namespace (IFLA_MASTER). Frames
 * received on a port no longer reach the port's own IP stack: the bridge learns their source address (forwarding
 * database, ageing_time), forwards unicast to the port that address was learnt on, floods broadcast, multicast and
 * unknown unicast to every other port, and hands frames for itself (its own address, broadcast, multicast) to its own
 * IP stack - the host side of a container network (docker0, podman0, cni-podman0). Frames the host sends on the
 * bridge go to the learnt port or are flooded. STP is off (stp_state 0, as docker and netavark configure it); a
 * bridge is a NO-CARRIER interface until one of its ports is running. No VLAN filtering (vlan_filtering 1 is refused),
 * no hairpin, no netfilter on bridged frames (br_netfilter): routed traffic in and out of the bridge goes through the
 * filter as on any interface.
 *
 * Everything runs under the big kernel lock, like the rest of the stack (netdev.h). */
#include "nlmsg.h"
#include "../../kernel/string.h"

#define IFLA_ADDRESS 1
#define IFLA_IFNAME 3
#define IFLA_MTU 4
#define IFLA_LINK 5
#define IFLA_MASTER 10
#define IFLA_LINKINFO 18
#define IFLA_NET_NS_PID 19
#define IFLA_NET_NS_FD 28
#define IFLA_LINK_NETNSID 37
#define IFLA_INFO_KIND 1
#define IFLA_INFO_DATA 2
#define IFLA_INFO_SLAVE_KIND 4
#define VETH_INFO_PEER 1
enum { IFLA_BR_FORWARD_DELAY = 1, IFLA_BR_HELLO_TIME, IFLA_BR_MAX_AGE, IFLA_BR_AGEING_TIME, IFLA_BR_STP_STATE, IFLA_BR_PRIORITY,
       IFLA_BR_VLAN_FILTERING, IFLA_BR_VLAN_PROTOCOL, IFLA_BR_GROUP_FWD_MASK, IFLA_BR_MCAST_SNOOPING = 23, IFLA_BR_VLAN_DEFAULT_PVID = 39,
       IFLA_BR_MCAST_QUERIER = 25, IFLA_BR_NF_CALL_IPTABLES = 36 };

static void random_mac(uint8_t mac[6]) {
    uint32_t a = net_random32(), b = net_random32();
    mac[0] = (uint8_t)((a & 0xFE) | 0x02); mac[1] = (uint8_t)(a >> 8); mac[2] = (uint8_t)(a >> 16); mac[3] = (uint8_t)(a >> 24);
    mac[4] = (uint8_t)b; mac[5] = (uint8_t)(b >> 8);   /* unicast, locally administered */
}
static bool admin_over(struct net* net) { return credentials_capable(credentials_current(), net_owner(net), 12); }

/* ---- veth ---- */
struct veth { struct netdev* peer; };
static void veth_carrier(struct netdev* dev) {
    struct veth* v = dev->priv; struct netdev* peer = v ? v->peer : NULL;
    bool on = (dev->flags & IFF_UP) && peer && peer->present && (peer->flags & IFF_UP);
    if (dev->carrier != on) netdev_set_carrier(dev, on);
    if (peer && peer->present && peer->carrier != on) { struct net* previous = net_enter(peer->net); netdev_set_carrier(peer, on); net_leave(previous); }
}
static int veth_xmit(struct netdev* dev, const void* data, unsigned length) {
    struct veth* v = dev->priv; struct netdev* peer = v ? v->peer : NULL;
    if (!peer || !peer->present || !(peer->flags & IFF_UP)) return -100;
    if (length < ETH_HEADER_LEN || length > peer->mtu + ETH_HEADER_LEN + 4) { peer->stats.rx_dropped++; return 0; }   /* (Linux: dropped, counted) */
    return netns_backlog_queue(peer, data, length, 0, false);
}
static void veth_state(struct netdev* dev) { veth_carrier(dev); }
static void veth_destroy(struct netdev* dev) {   /* netdev_unregister: the peer goes too */
    struct veth* v = dev->priv; if (!v) return;
    struct netdev* peer = v->peer; dev->priv = NULL; net_free(v, sizeof(*v));
    if (!peer) return;
    struct veth* pv = peer->priv; if (pv) pv->peer = NULL;
    if (peer->present) netdev_unregister(peer);
}
static const struct netdev_ops veth_ops = {veth_xmit, NULL, veth_destroy, veth_state};
bool veth_peer_info(const struct netdev* dev, unsigned* ifindex, struct net** net) {
    if (dev->ops != &veth_ops || !dev->priv) return false;
    struct netdev* peer = ((struct veth*)dev->priv)->peer;
    if (!peer || !peer->present) return false;
    *ifindex = peer->index; *net = peer->net; return true;
}
static struct netdev* veth_make(const char* name, const uint8_t* address) {
    struct netdev* d = netdev_create(name, ARPHRD_ETHER, &veth_ops, NULL); if (!d) return NULL;
    struct veth* v = net_alloc(sizeof(*v)); if (!v) { netdev_unregister(d); return NULL; }
    memset(v, 0, sizeof(*v)); d->priv = v;
    strcpy(d->kind, "veth"); d->max_mtu = 65535; d->carrier = false;
    if (address) memcpy(d->addr, address, 6); else random_mac(d->addr);
    memcpy(d->perm_addr, d->addr, 6);
    netproc_conf_defaults(d);
    return d;
}
/* rtnetlink kind "veth": `data` is IFLA_INFO_DATA (VETH_INFO_PEER: ifinfomsg + the peer's attributes). */
int veth_newlink(const char* name, const struct nl_attr_view* data, struct netdev** out) {
    struct nl_attr_view peer_attrs[64]; memset(peer_attrs, 0, sizeof(peer_attrs));
    char peer_name[IFNAMSIZ + 1] = {0}; struct net* peer_net = net_cur; const uint8_t* peer_address = NULL; unsigned peer_mtu = 0;
    if (data && data->present) {
        struct nl_attr_view info[4]; if (!nl_parse(data->data, data->length, info, 3)) return -22;
        if (info[VETH_INFO_PEER].present) {
            if (info[VETH_INFO_PEER].length < 16) return -22;
            if (!nl_parse(info[VETH_INFO_PEER].data + 16, info[VETH_INFO_PEER].length - 16u, peer_attrs, 63)) return -22;
            if (peer_attrs[IFLA_IFNAME].present && (!nl_string(&peer_attrs[IFLA_IFNAME], peer_name, sizeof(peer_name)) || strlen(peer_name) >= IFNAMSIZ)) return -22;
            int error = 0;
            if (peer_attrs[IFLA_NET_NS_FD].present) peer_net = netns_from_fd((int)nl_u32(&peer_attrs[IFLA_NET_NS_FD]), &error);
            else if (peer_attrs[IFLA_NET_NS_PID].present) peer_net = netns_from_pid(nl_u32(&peer_attrs[IFLA_NET_NS_PID]), &error);
            if (!peer_net) return error;
            if (peer_net != net_cur && !admin_over(peer_net)) return -1;
            if (peer_attrs[IFLA_ADDRESS].present) {
                if (peer_attrs[IFLA_ADDRESS].length != 6) return -22;
                peer_address = peer_attrs[IFLA_ADDRESS].data;
                if ((peer_address[0] & 1) || !(peer_address[0] | peer_address[1] | peer_address[2] | peer_address[3] | peer_address[4] | peer_address[5])) return -99;
            }
            if (peer_attrs[IFLA_MTU].present) peer_mtu = nl_u32(&peer_attrs[IFLA_MTU]);
        }
    }
    struct netdev* d = veth_make(name, NULL); if (!d) return netdev_by_name(name) ? -17 : -12;
    struct net* previous = net_enter(peer_net);
    char final_peer[IFNAMSIZ]; int error = netdev_name_template(peer_name, "veth%d", final_peer);
    struct netdev* p = NULL;
    if (!error && netdev_by_name(final_peer)) error = -17;
    if (!error && !(p = veth_make(final_peer, peer_address))) error = -12;
    if (p && peer_mtu && netdev_set_mtu(p, peer_mtu)) { netdev_unregister(p); p = NULL; error = -22; }
    net_leave(previous);
    if (!p) { netdev_unregister(d); return error; }
    ((struct veth*)d->priv)->peer = p; ((struct veth*)p->priv)->peer = d;
    previous = net_enter(peer_net); rtnl_notify_link(p, 16 /* RTM_NEWLINK */); net_leave(previous);
    *out = d; return 0;
}

/* ---- bridge ---- */
#define FDB_ENTRIES 256
struct fdb_entry { uint8_t mac[6]; bool used; unsigned port; uint64_t seen_ns; };
struct bridge {
    struct fdb_entry fdb[FDB_ENTRIES];
    uint32_t forward_delay, hello_time, max_age, ageing_time, stp_state, mcast_snooping, nf_call_iptables;   /* clock_t (1/100 s) as Linux */
    uint16_t priority, group_fwd_mask;
    unsigned next_victim;
};
static const struct netdev_ops bridge_ops;
static struct bridge* bridge_of(struct netdev* dev) { return dev && dev->ops == &bridge_ops ? dev->priv : NULL; }
static struct netdev* master_of(struct netdev* port) {   /* in the port's namespace */
    if (!port->master) return NULL;
    for (struct netdev* d = port->net->devices; d; d = d->next) if (d->index == port->master) return bridge_of(d) ? d : NULL;
    return NULL;
}
static void bridge_carrier(struct netdev* br) {   /* up while one of its ports runs (Linux br_port_carrier_check) */
    bool on = false;
    for (struct netdev* d = br->net->devices; d && !on; d = d->next) if (d->master == br->index && netdev_running(d)) on = true;
    if (br->carrier != on) { struct net* previous = net_enter(br->net); netdev_set_carrier(br, on); net_leave(previous); }
}
static struct fdb_entry* fdb_find(struct bridge* b, const uint8_t* mac, uint64_t now) {
    uint64_t age = (uint64_t)b->ageing_time * 10000000ULL;
    for (unsigned i = 0; i < FDB_ENTRIES; i++)
        if (b->fdb[i].used && !memcmp(b->fdb[i].mac, mac, 6)) { if (now - b->fdb[i].seen_ns > age) { b->fdb[i].used = false; return NULL; } return &b->fdb[i]; }
    return NULL;
}
static void fdb_learn(struct bridge* b, const uint8_t* mac, unsigned port, uint64_t now) {
    if (mac[0] & 1) return;
    struct fdb_entry* e = fdb_find(b, mac, now);
    if (!e) {
        for (unsigned i = 0; i < FDB_ENTRIES && !e; i++) if (!b->fdb[i].used) e = &b->fdb[i];
        if (!e) { e = &b->fdb[b->next_victim]; b->next_victim = (b->next_victim + 1) % FDB_ENTRIES; }
        memcpy(e->mac, mac, 6); e->used = true;
    }
    e->port = port; e->seen_ns = now;
}
static void fdb_forget_port(struct bridge* b, unsigned port) { for (unsigned i = 0; i < FDB_ENTRIES; i++) if (b->fdb[i].port == port) b->fdb[i].used = false; }
/* Send `frame` out of every port of `br` but `except` (flooding); 0 when one port took it. */
static int flood(struct netdev* br, struct netdev* except, const uint8_t* frame, unsigned length) {
    int result = -100;
    for (struct netdev* d = br->net->devices; d; d = d->next) {
        if (d->master != br->index || d == except || !netdev_running(d)) continue;
        if (netdev_xmit(d, frame, length, be16(frame + 12)) == 0) result = 0;
    }
    return result;
}
static int forward(struct netdev* br, struct netdev* ingress, const uint8_t* frame, unsigned length) {
    struct bridge* b = br->priv;
    if (!(frame[0] & 1)) {
        struct fdb_entry* e = fdb_find(b, frame, net_now());
        if (e) {
            if (ingress && e->port == ingress->index) return 0;   /* the destination is behind the port it came from */
            for (struct netdev* d = br->net->devices; d; d = d->next)
                if (d->index == e->port && d->master == br->index) return netdev_running(d) ? netdev_xmit(d, frame, length, be16(frame + 12)) : -100;
            e->used = false;
        }
    }
    return flood(br, ingress, frame, length);
}
/* netdev_receive, for a frame that arrived on a bridge port: always consumed. */
bool bridge_port_receive(struct netdev* port, const uint8_t* frame, unsigned length) {
    struct netdev* br = master_of(port);
    if (!br) { port->master = 0; return false; }   /* (its bridge is gone: an ordinary interface again) */
    if (!(port->flags & IFF_UP) || !(br->flags & IFF_UP)) { port->stats.rx_dropped++; return true; }
    struct bridge* b = br->priv;
    uint8_t first = frame[0];
    if ((first & 1) && frame[0] == 0x01 && frame[1] == 0x80 && frame[2] == 0xC2 && frame[3] == 0 && frame[4] == 0 && frame[5] <= 0x0F &&
        !(b->group_fwd_mask & (1U << frame[5]))) return true;   /* link-local group (STP BPDUs, LLDP, 802.1X): not forwarded, STP off */
    fdb_learn(b, frame + 6, port->index, net_now());
    bool local = !memcmp(frame, br->addr, 6), group = (first & 1) != 0;
    if (!local) forward(br, port, frame, length);
    if (local || group) netdev_receive(br, frame, length);   /* the host side of the bridge */
    return true;
}
static int bridge_xmit(struct netdev* br, const void* data, unsigned length) {
    if (length < ETH_HEADER_LEN) return -22;
    return forward(br, NULL, data, length);
}
static void bridge_destroy(struct netdev* br) {
    for (struct netdev* d = br->net->devices; d; d = d->next) if (d->master == br->index) bridge_port_detach(d);
    struct bridge* b = br->priv; br->priv = NULL;
    if (b) net_free(b, sizeof(*b));
}
static const struct netdev_ops bridge_ops = {bridge_xmit, NULL, bridge_destroy, NULL};
static int bridge_apply(struct bridge* b, const struct nl_attr_view* data) {
    if (!data || !data->present) return 0;
    struct nl_attr_view a[48]; if (!nl_parse(data->data, data->length, a, 47)) return -22;
    if (a[IFLA_BR_VLAN_FILTERING].present && nl_u8(&a[IFLA_BR_VLAN_FILTERING])) return -95;   /* not implemented: refuse, never pretend */
    if (a[IFLA_BR_STP_STATE].present && nl_u32(&a[IFLA_BR_STP_STATE])) return -95;            /* STP is not implemented */
    if (a[IFLA_BR_FORWARD_DELAY].present) b->forward_delay = nl_u32(&a[IFLA_BR_FORWARD_DELAY]);
    if (a[IFLA_BR_HELLO_TIME].present) b->hello_time = nl_u32(&a[IFLA_BR_HELLO_TIME]);
    if (a[IFLA_BR_MAX_AGE].present) b->max_age = nl_u32(&a[IFLA_BR_MAX_AGE]);
    if (a[IFLA_BR_AGEING_TIME].present) { uint32_t t = nl_u32(&a[IFLA_BR_AGEING_TIME]); b->ageing_time = t < 10 ? 10 : t; }
    if (a[IFLA_BR_PRIORITY].present) b->priority = nl_u16(&a[IFLA_BR_PRIORITY]);
    if (a[IFLA_BR_GROUP_FWD_MASK].present) { uint16_t m = nl_u16(&a[IFLA_BR_GROUP_FWD_MASK]); if (m & 0x0007) return -22; b->group_fwd_mask = m; }   /* (Linux: STP/PAUSE/802.1X never) */
    if (a[IFLA_BR_MCAST_SNOOPING].present) b->mcast_snooping = nl_u8(&a[IFLA_BR_MCAST_SNOOPING]);
    if (a[IFLA_BR_NF_CALL_IPTABLES].present) b->nf_call_iptables = nl_u8(&a[IFLA_BR_NF_CALL_IPTABLES]);
    return 0;
}
int bridge_newlink(const char* name, const struct nl_attr_view* data, struct netdev** out) {
    struct bridge* b = net_alloc(sizeof(*b)); if (!b) return -12;
    memset(b, 0, sizeof(*b));
    b->forward_delay = 1500; b->hello_time = 200; b->max_age = 2000; b->ageing_time = 30000; b->priority = 0x8000; b->mcast_snooping = 1;
    int error = bridge_apply(b, data); if (error) { net_free(b, sizeof(*b)); return error; }
    struct netdev* d = netdev_create(name, ARPHRD_ETHER, &bridge_ops, b);
    if (!d) { net_free(b, sizeof(*b)); return netdev_by_name(name) ? -17 : -12; }
    strcpy(d->kind, "bridge"); d->max_mtu = 65535; d->carrier = false;
    random_mac(d->addr); memcpy(d->perm_addr, d->addr, 6);
    netproc_conf_defaults(d);
    *out = d; return 0;
}
int bridge_changelink(struct netdev* br, const struct nl_attr_view* data) {
    struct bridge* b = bridge_of(br); if (!b) return -95;
    struct bridge copy = *b; int error = bridge_apply(&copy, data); if (error) return error;
    *b = copy; return 0;
}
void bridge_port_detach(struct netdev* port) {
    struct netdev* br = master_of(port);
    port->master = 0;
    netdev_promiscuity(port, -1);
    if (br) { fdb_forget_port(br->priv, port->index); bridge_carrier(br); }
    struct net* previous = net_enter(port->net); rtnl_notify_link(port, 16 /* RTM_NEWLINK */); net_leave(previous);
}
/* IFLA_MASTER: make `port` a port of the bridge with ifindex `master` (0: no bridge). */
int bridge_set_master(struct netdev* port, unsigned master) {
    if (!master) { if (port->master) bridge_port_detach(port); return 0; }
    struct netdev* br = netdev_by_index(master);
    if (!br || !bridge_of(br)) return br ? -95 : -19;
    if (port->master == master) return 0;
    if (port == br || bridge_of(port) || port->type != ARPHRD_ETHER || port == netdev_lo) return -22;   /* Ethernet, no loops, no nesting */
    if (port->master) bridge_port_detach(port);
    port->master = master;
    netdev_promiscuity(port, 1);   /* a port receives every frame (Linux br_add_if) */
    bridge_carrier(br);
    rtnl_notify_link(port, 16 /* RTM_NEWLINK */);
    return 0;
}
/* netdev.c link_changed: a port's state changed (the bridge's carrier follows its ports) */
void bridge_port_changed(struct netdev* port) { struct netdev* br = master_of(port); if (br) bridge_carrier(br); }

/* ---- rtnetlink dump attributes (netlink.c link_fill) ---- */
bool veth_bridge_fill(struct nl_builder* b, struct netdev* d) {
    if (d->master) nl_attr32(b, IFLA_MASTER, d->master);
    unsigned peer; struct net* peer_net;
    if (veth_peer_info(d, &peer, &peer_net)) {
        nl_attr32(b, IFLA_LINK, peer);
        if (peer_net != d->net) nl_attr32(b, IFLA_LINK_NETNSID, peer_net->slot);   /* (nsids: netlink.c RTM_GETNSID) */
    }
    struct bridge* br = bridge_of(d);
    if (d->ops != &veth_ops && !br && !d->master) return false;
    nl_nest_begin(b, IFLA_LINKINFO);
    if (d->ops == &veth_ops) nl_attr_string(b, IFLA_INFO_KIND, "veth");
    else if (br) {
        nl_attr_string(b, IFLA_INFO_KIND, "bridge");
        nl_nest_begin(b, IFLA_INFO_DATA);
        nl_attr32(b, IFLA_BR_FORWARD_DELAY, br->forward_delay); nl_attr32(b, IFLA_BR_HELLO_TIME, br->hello_time);
        nl_attr32(b, IFLA_BR_MAX_AGE, br->max_age); nl_attr32(b, IFLA_BR_AGEING_TIME, br->ageing_time);
        nl_attr32(b, IFLA_BR_STP_STATE, br->stp_state); nl_attr16(b, IFLA_BR_PRIORITY, br->priority);
        nl_attr8(b, IFLA_BR_VLAN_FILTERING, 0); nl_attr16(b, IFLA_BR_GROUP_FWD_MASK, br->group_fwd_mask);
        nl_attr8(b, IFLA_BR_MCAST_SNOOPING, (uint8_t)br->mcast_snooping);
        nl_nest_end(b);
    } else if (d->kind[0]) nl_attr_string(b, IFLA_INFO_KIND, d->kind);
    if (d->master) nl_attr_string(b, IFLA_INFO_SLAVE_KIND, "bridge");
    nl_nest_end(b);
    return true;
}
