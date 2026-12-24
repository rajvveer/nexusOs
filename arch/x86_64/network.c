/* Protocol dispatch happens at scheduler/syscall boundaries, never in the NIC IRQ.
 * native_network_poll() runs on every scheduler pass, so it must be nearly free
 * when nothing happened: NIC registers are touched only after the NIC IRQ
 * flagged receive work, and protocol timers / socket wakeups run at most once
 * per millisecond (or right after received frames). The interface layer
 * (netdev.c: lo, eth0, tun/tap, WireGuard; IPv6, routing, the packet filter)
 * starts after the legacy IPv4 modules it wraps. */
#include "netdev.h"
#include "mt7922dma.h"
#include "wgcrypto.h"
#include "../../kernel/net.h"
#include "../../kernel/pci.h"
#include "../../kernel/arp.h"
#include "../../kernel/ip.h"
#include "../../kernel/icmp.h"
#include "../../kernel/udp.h"
#include "../../kernel/tcp.h"
#include "../../kernel/firewall.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

volatile uint32_t system_ticks;
static bool ready,stack;   /* ready: a NIC drives the wire; stack: IP/TCP/UDP are up (loopback works without a NIC) */
bool native_network_available(void) { return ready; }
uint64_t nl80211_background_pages(void);   /* nl80211.c */
/* net3b: TCP connections and sockets live in each namespace's lists (netns.h) */
uint64_t native_network_background_pages(void) {
    struct net* previous = net_enter(&init_net);
    if (!netns_walk_depth && netns_reap_pending()) netns_reap();   /* (namespaces whose teardown waits for the poll) */
    netns_walk_depth++;
    uint64_t pages = 0;
    netns_foreach(n) { net_enter(n); tcp_collect(); pages += tcp_background_pages() + inet_background_pages(); }
    netns_walk_depth--; net_leave(previous);
    return pages + net_background_pages() + nl80211_background_pages();
}
void igmp_poll(uint64_t now);
void ip4_hold_poll(uint64_t now);   /* net4.c: one-shot packets waiting for ARP */
void native_network_init(void) {
    pci_init();net_init();
    ready=native_nic_init();
    if(ready)arp_init();else{vga_print("[64] No native Ethernet device: loopback only\n");ip_set_config(0,0,0,0);}   /* only 127/8 is ours */
    ip_init();icmp_init();udp_init();tcp_init();firewall_init();
    if(!wgcrypto_selftest())panic("network crypto self-test (BLAKE2s/X25519/ChaCha20-Poly1305 vectors)");
    netdev_init();stack=true;
    vga_print("[64] Network interfaces: lo");if(netdev_eth0){vga_print(", ");vga_print(netdev_eth0->name);}
    vga_print("; IPv6, routing policy, neighbour discovery ready\n");
    if(!ready)return;
    arp_announce();
    native_dhcp_start();
}
#define TIMER_PERIOD_NS 1000000ULL
static uint64_t next_timers;
/* net3b: the NIC, the loopback ring, Wi-Fi and DHCP belong to the initial namespace; the netns backlog delivers into
 * each frame's namespace; timers, TCP batches and socket polls run in every namespace (netns_foreach). */
void tcp_batch_flush(void); void native_nic_tx_release(void);
static void batch_end_all(void) { netns_foreach(n) { net_enter(n); tcp_batch_flush(); } net_enter(&init_net); native_nic_tx_release(); }   /* (one tcp_batch_begin: one hold) */
void native_network_poll(void) {
    if(!stack||net_is_busy())return;
    bool frames=ready&&native_nic_rx_pending(),loop=ip_loopback_pending(),air=wifi_rx_pending();   /* air: the virtual Wi-Fi medium */
    uint64_t now=native_clock_ns();
    if(!frames&&!loop&&!air&&!wireguard_rx_pending()&&now<next_timers)return;
    struct net* previous=net_enter(&init_net);
    if(netns_reap_pending())netns_reap();   /* namespaces whose last reference went */
    netns_walk_depth++;
    system_ticks=(uint32_t)(now/(1000000000ULL*65536/1193182));
    if(frames||loop){tcp_batch_begin();if(frames)native_nic_poll();if(loop){ip_loopback_poll();netns_backlog_poll();}batch_end_all();}
    if(air){tcp_batch_begin();wifi_rx_flush();batch_end_all();} /* NIC frames, loopback (ip.c), veth and namespace loopback (netns.c) */
    if(wireguard_rx_pending()){tcp_batch_begin();wireguard_rx_flush();batch_end_all();} /* what came out of a tunnel (each packet in its device's namespace) */
    if(now>=next_timers){
        now=native_clock_ns();   /* the frames above left later stamps: `now - stamp` in the timers must not wrap */
        next_timers=now+TIMER_PERIOD_NS;
        netns_foreach(n){net_enter(n);tcp_timer();tcp_collect();if(n==&init_net&&ready)native_dhcp_poll();netdev_poll(now);igmp_poll(now);if(n==&init_net)ip4_hold_poll(now);}
    }
    netns_foreach(n){net_enter(n);inet_poll();}
    netns_walk_depth--;
    net_leave(previous);
}
/* Tickless idle (tick.c): when this poll needs the boot CPU next while the system idles: received frames and loopback
 * packets at once, the 1 ms protocol timer while a TCP connection has a timer running, else the slow timers (DHCP,
 * neighbour discovery, IGMP, WireGuard, NIC link watchdog, TIME_WAIT / orphan reaping, keepalives) every NET_IDLE_NS. */
#define NET_IDLE_NS 250000000ULL
/* A quiet network (perf3, wave 3): no frame in or out on any interface and no carrier change for NET_QUIET_NS. The slow
 * timers above only have short work after traffic (ARP/ND resolution and retries, DAD, router solicitations, held
 * packets, TCP closing states), so a quiet machine does not wake 4 times a second for them: it wakes for the DHCP
 * lease (renew/rebind/expiry, exact), a TCP keepalive (exact), and otherwise every NET_QUIET_PASS_NS for what has no
 * deadline of its own (NIC watchdog: dead device / link without an interrupt line; route, address, conntrack and
 * set-element expiry) - Linux's e1000e watchdog is a 2 s timer. WireGuard peers keep the 250 ms cadence. */
#define NET_QUIET_NS 30000000000ULL
#define NET_QUIET_PASS_NS 10000000000ULL
bool tcp_timers_idle(void);
uint64_t tcp_slow_next(uint64_t now);       /* kernel/tcp.c: closing states -> now, keepalive deadline, else ~0 */
uint64_t native_dhcp_next_event(void);      /* dhcp64.c */
static uint64_t traffic_seen, traffic_at, quiet_pass;
static uint64_t traffic(void) {
    uint64_t n = 0;
    netns_foreach(net) for (struct netdev* d = net->devices; d; d = d->next) n += d->stats.rx_packets + d->stats.tx_packets + d->carrier_changes + (d->carrier ? 1 : 0);
    for (int i = 0; i < net_device_count(); i++) { net_device_t* hw = net_get_device(i); if (hw) n += hw->stats.rx_packets + hw->stats.tx_packets + (hw->link_up ? 1 : 0); }
    return n;
}
static bool wireguard_up(void) { netns_foreach(net) for (struct netdev* d = net->devices; d; d = d->next) if (!strcmp(d->kind, "wireguard")) return true; return false; }
static bool tcp_timers_idle_all(void) {   /* net3b: every namespace's connections */
    bool idle = true; struct net* previous = net_enter(&init_net);
    netns_foreach(n) { net_enter(n); if (!tcp_timers_idle()) { idle = false; break; } }
    net_leave(previous); return idle;
}
static uint64_t tcp_slow_next_all(uint64_t now) {
    uint64_t due = ~0ULL; struct net* previous = net_enter(&init_net);
    netns_foreach(n) { net_enter(n); uint64_t at = tcp_slow_next(now); if (at < due) due = at; }
    net_leave(previous); return due;
}
uint64_t native_network_next_event(uint64_t now) {
    if(!stack) return ~0ULL;
    if(net_is_busy()||(ready&&native_nic_rx_pending())||ip_loopback_pending()||wireguard_rx_pending()) return now;
    if(rz_pci_active()||!tcp_timers_idle_all()) return next_timers;
    uint64_t seen = traffic();
    if (seen != traffic_seen || !traffic_at) { traffic_seen = seen; traffic_at = now; }
    uint64_t slow = tcp_slow_next_all(now);
    if (now - traffic_at < NET_QUIET_NS || slow <= now || wireguard_up()) { quiet_pass = 0; return next_timers + NET_IDLE_NS; }
    if (!quiet_pass || quiet_pass <= next_timers) quiet_pass = next_timers + NET_QUIET_PASS_NS;   /* after the last slow pass */
    uint64_t due = quiet_pass, dhcp = native_dhcp_next_event();
    if (dhcp < due) due = dhcp;
    if (slow < due) due = slow;
    return due > next_timers ? due : next_timers;
}
/* A loopback packet was queued. In a system call its own CPU delivers it before the call returns or sleeps
 * (task_loopback_deliver: no IPI, no second CPU); anywhere else the BSP's scheduler loop does (wake it when it halts). */
static bool delivering;   /* native_loopback_poll runs (big lock) */
void native_network_kick(void) {   /* abi3b: the fence orders the queueing before the idle check (tick.c tick_idle_enter) */
    if(cpu_count>1&&cpu_self()->index!=0){ __atomic_thread_fence(__ATOMIC_SEQ_CST); if(__atomic_load_n(&cpus[0].idle,__ATOMIC_SEQ_CST))smp_send_ipi(0,VEC_WAKE); }
}
void native_loopback_kick(void) { if(!delivering&&!cpu_self()->task)native_network_kick(); }
/* Deliver what the loopback device and the netns backlog (veth, the loopback of the other namespaces) hold, and the few
 * answers that causes (ACKs, window updates, the sender's next segments). Context as in native_network_poll: big lock,
 * no current task. */
#define LOOPBACK_ROUNDS 8
bool native_loopback_poll(void) {
    if(!stack||net_is_busy())return false;
    system_ticks=(uint32_t)(native_clock_ns()/(1000000000ULL*65536/1193182));
    struct net* previous=net_enter(&init_net);
    delivering=true;netns_walk_depth++;
    for(unsigned round=0;round<LOOPBACK_ROUNDS&&((ip_loop_count|netns_backlog_count)||wireguard_rx_pending());round++){tcp_batch_begin();ip_loopback_poll();netns_backlog_poll();wireguard_rx_flush();batch_end_all();}
    delivering=false;
    netns_foreach(n){net_enter(n);inet_poll();}
    netns_walk_depth--;net_leave(previous);return true;
}
bool native_network_selftest(uint16_t port) {
    if(!ready||!port||net_cur!=&init_net)return false;
    native_network_poll();
    uint64_t before=memory_used_pages();
    tcp_conn_t* connection=tcp_connect(0x0A000202,port,tcp_ephemeral_port());
    if(!connection)return false;
    tcp_retain(connection);
    uint64_t deadline=native_clock_ns()+90000000000ULL;
    while(!connection->connected&&!connection->closed&&native_clock_ns()<deadline){native_network_poll();__asm__ volatile("sti; hlt; cli" ::: "memory");}
    const char request[]="NEXUS64-NET\n";
    bool success=connection->connected&&tcp_send_nb(connection,request,sizeof(request)-1)==sizeof(request)-1;
    uint64_t total=0;uint8_t buffer[4096];bool eof=false;
    while(success&&!eof&&native_clock_ns()<deadline){
        native_network_poll();int size;
        while((size=tcp_recv(connection,buffer,sizeof(buffer)))>0){
            for(int i=0;i<size;i++)if(buffer[i]!=(uint8_t)(((total+(unsigned)i)*37+11)&255))success=false;
            total+=(unsigned)size;if(total>2*1024*1024)success=false;
        }
        if(size<0)eof=true;
        if(!eof)__asm__ volatile("sti; hlt; cli" ::: "memory");
    }
    success=success&&eof&&total==2*1024*1024;
    tcp_close(connection);deadline=native_clock_ns()+5000000000ULL;
    while(connection->active&&native_clock_ns()<deadline){native_network_poll();__asm__ volatile("sti; hlt; cli" ::: "memory");}
    success=success&&!connection->active;tcp_release(connection);tcp_collect();
    if(memory_used_pages()!=before)success=false;
    vga_print(success?"[64] NATIVE NETWORK 2 MIB STREAM PASSED\n":"[64] NATIVE NETWORK STREAM FAILED\n");
    return success;
}
