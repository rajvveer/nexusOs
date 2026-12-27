/* Production connection tracking (arch/x86_64/conntrack.c) with a deterministic clock: what a dropped packet leaves
 * behind, what a full table gives up, and how far the search for a NAT port goes. */
#include "../kernel/types.h"
#undef NULL
#include <stdio.h>
#include <stdlib.h>
#undef NDEBUG
#include <assert.h>
#define NEXUS_NATIVE64 1
#include "../arch/x86_64/conntrack.c"
static struct net test_net = {.ct_next_id = 1}; struct net* net_cur = &test_net;   /* each network namespace tracks its own connections */
static uint64_t clock_ns = 1000000000ULL;
static unsigned blocks, draws;
uint64_t native_clock_ns(void) { return clock_ns; }
void* net_alloc(unsigned size) { void* p = calloc(1, size); assert(p); blocks++; return p; }
void net_free(void* p, unsigned size) { assert(p && blocks && size == sizeof(struct conntrack)); blocks--; free(p); }
uint32_t get_random_u32_below(uint32_t ceiling) {
    static uint32_t state = 1; draws++; state = state * 1664525u + 1013904223u; return (uint32_t)((uint64_t)state * ceiling >> 32);
}
unsigned ip6a_text(const struct ip6a* a, char* out) { (void)a; strcpy(out, "::"); return 2; }
void ip_to_string(uint32_t ip, char* out) { sprintf(out, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255); }
void uint_to_str(uint32_t value, char* text) { sprintf(text, "%u", value); }

#define ME 0xC0A8320AU
#define PEER 0xC0000250U
#define SYN 2
#define ACK 16
#define RST 4
/* One packet at a hook. ICMP: `sport` is the echo id, `dport` the type. */
static uint8_t wire[16][80]; static unsigned slot;
static struct nf_packet packet(uint8_t proto, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, uint8_t flags) {
    uint8_t* p = wire[slot++ % 16]; memset(p, 0, 80); p[0] = 0x45; p[9] = proto; put32(p + 12, src); put32(p + 16, dst);
    if (proto == IPPROTO_ICMP) { p[20] = (uint8_t)dport; put16(p + 24, sport); } else { put16(p + 20, sport); put16(p + 22, dport); p[33] = flags; }
    return (struct nf_packet){.family = AF_INET, .data = p, .length = 48, .l4_offset = 20, .l4_proto = proto};
}
static struct nf_packet track(uint8_t proto, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, uint8_t flags) {
    struct nf_packet p = packet(proto, src, dst, sport, dport, flags); conntrack_track(&p); return p;
}
#define NEW (1u << 3)
#define ESTABLISHED (1u << 1)
#define RELATED (1u << 2)
#define INVALID 1u
static struct nf_packet icmp_error(const struct nf_packet* about, uint32_t from) {
    struct nf_packet e = packet(IPPROTO_ICMP, from, be32(about->data + 12), 0, 3, 0);
    memcpy((uint8_t*)e.data + 28, about->data, 48); e.length = 76; conntrack_track(&e); return e;
}
static void connect_tcp(uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport) {
    struct nf_packet p = track(IPPROTO_TCP, src, dst, sport, dport, SYN); assert(conntrack_state_bits(&p) == NEW);
    p = track(IPPROTO_TCP, dst, src, dport, sport, SYN | ACK); assert(conntrack_state_bits(&p) == ESTABLISHED);
    p = track(IPPROTO_TCP, src, dst, sport, dport, ACK); assert(conntrack_state_bits(&p) == ESTABLISHED && (conntrack_status(&p) & IPS_ASSURED));
}
static bool known(uint8_t proto, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport) {
    struct nf_packet p = packet(proto, src, dst, sport, dport, ACK); conntrack_lookup(&p); return p.ct && conntrack_state_bits(&p) == ESTABLISHED;
}
static void dropped_packets(void) {
    struct nf_packet p = track(IPPROTO_TCP, PEER, ME, 1000, 22, SYN); assert(conntrack_count() == 1 && conntrack_state_bits(&p) == NEW);
    conntrack_drop(&p); assert(!p.ct && !conntrack_count() && !blocks);
    /* a reject answers the packet before it is dropped: the reset is part of the flow, the flow still goes */
    p = track(IPPROTO_TCP, PEER, ME, 1000, 22, SYN); struct nf_packet reset = track(IPPROTO_TCP, ME, PEER, 22, 1000, RST | ACK);
    assert(conntrack_count() == 1 && conntrack_state_bits(&reset) == ESTABLISHED); conntrack_drop(&p); assert(!conntrack_count() && !blocks);
    /* dropped at a later hook, which looks the entry up again */
    p = track(IPPROTO_UDP, ME, PEER, 5000, 53, 0); struct nf_packet later = p; later.ct = NULL; conntrack_lookup(&later);
    assert(later.ct == p.ct); conntrack_drop(&later); assert(!conntrack_count());
    /* an ICMP error about a packet that was dropped is about nothing */
    p = track(IPPROTO_UDP, PEER, ME, 9, 9, 0); struct nf_packet error = icmp_error(&p, 0x0A000001); assert(conntrack_state_bits(&error) == RELATED);
    conntrack_drop(&p); error = icmp_error(&p, 0x0A000001); assert(conntrack_state_bits(&error) == INVALID && !conntrack_count());
    /* only the packet that made the entry takes it along */
    p = track(IPPROTO_UDP, PEER, ME, 7, 7, 0); p = track(IPPROTO_UDP, PEER, ME, 7, 7, 0); conntrack_drop(&p); assert(conntrack_count() == 1);
    connect_tcp(PEER, ME, 2000, 80); p = track(IPPROTO_TCP, PEER, ME, 2000, 80, ACK); conntrack_drop(&p);
    assert(conntrack_count() == 2 && known(IPPROTO_TCP, ME, PEER, 80, 2000));
    p = packet(IPPROTO_UDP, 1, 2, 3, 4, 0); conntrack_drop(&p); conntrack_flush(); assert(!conntrack_count() && !blocks);
}
static void full_table(void) {
    connect_tcp(ME, PEER, 40000, 443);   /* idle from now on */
    track(IPPROTO_UDP, ME, PEER, 40001, 53, 0); track(IPPROTO_UDP, PEER, ME, 53, 40001, 0); assert(known(IPPROTO_UDP, PEER, ME, 53, 40001));
    clock_ns += 1000000000ULL;
    for (unsigned i = 0; i < 20000; i++) {   /* new flows without an answer, faster than they expire */
        clock_ns += 1000; track(i & 1 ? IPPROTO_UDP : IPPROTO_TCP, 0x0B000000U + i, ME, (uint16_t)(1024 + i), 22, SYN); assert(conntrack_count() <= CT_MAX);
    }
    assert(conntrack_count() == CT_MAX && known(IPPROTO_TCP, PEER, ME, 443, 40000) && known(IPPROTO_UDP, PEER, ME, 53, 40001));
    /* the machine's own new connection is tracked and its answer accepted although the flood goes on */
    struct nf_packet p = track(IPPROTO_TCP, ME, PEER, 40002, 80, SYN); assert(p.ct && conntrack_state_bits(&p) == NEW);
    for (unsigned i = 0; i < 1000; i++) { clock_ns += 1000; track(IPPROTO_TCP, 0x0C000000U + i, ME, 1024, 22, SYN); }
    p = track(IPPROTO_TCP, PEER, ME, 80, 40002, SYN | ACK); assert(conntrack_state_bits(&p) == ESTABLISHED);
    p = track(IPPROTO_TCP, ME, PEER, 40002, 80, ACK); assert(conntrack_state_bits(&p) == ESTABLISHED);
    /* answered echo requests: they push out each other and older datagram flows, never established connections */
    for (unsigned i = 0; i < 9000; i++) {
        clock_ns += 1000; track(IPPROTO_ICMP, 0x0D000000U + i, ME, (uint16_t)i, 8, 0); track(IPPROTO_ICMP, ME, 0x0D000000U + i, (uint16_t)i, 0, 0);
    }
    assert(conntrack_count() == CT_MAX && known(IPPROTO_TCP, PEER, ME, 443, 40000) && known(IPPROTO_TCP, PEER, ME, 80, 40002));
    /* nothing but established connections: the one that was silent for the longest time makes room */
    for (unsigned i = 0; i < CT_MAX; i++) { clock_ns += 1000; connect_tcp(0x0E000000U + i, ME, 3000, 80); }
    assert(conntrack_count() == CT_MAX && !known(IPPROTO_TCP, PEER, ME, 443, 40000) && known(IPPROTO_TCP, ME, 0x0E000000U + CT_MAX - 1, 80, 3000));
    /* an established connection outlives a quiet hour, everything unanswered or finished expires */
    track(IPPROTO_TCP, 0x0F000001U, ME, 1, 1, SYN); clock_ns += 3600000000000ULL; conntrack_poll(clock_ns); assert(conntrack_count() == CT_MAX - 1);
    conntrack_flush(); assert(!conntrack_count() && !blocks);
}
static void nat_ports(void) {
    /* many hosts behind this one use the same source port toward one server: every connection gets its own */
    struct ip6a outside = ip6a_from4(ME); struct nf_packet p; static uint8_t used[65536];
    for (unsigned i = 0; i < 1000; i++) {
        p = track(IPPROTO_TCP, 0x0A000100U + i, PEER, 5555, 443, SYN); draws = 0;
        assert(!conntrack_nat_bind(&p, 0, &outside, NULL, 0, 0, false, 2) && draws <= 96);
        uint16_t port = p.ct->reply.dst_port; assert(port >= 1024 && !used[port]); used[port] = 1;
    }
    conntrack_flush();
    /* a range that is used up is an error after a bounded search */
    for (unsigned i = 0; i < 101; i++) {
        p = track(IPPROTO_TCP, 0x0A000100U + i, PEER, 5555, 443, SYN);
        assert(conntrack_nat_bind(&p, 0, &outside, NULL, 2000, 2099, false, 2) == (i < 100 ? 0 : -28));
    }
    conntrack_drop(&p); assert(conntrack_count() == 100); conntrack_flush(); assert(!blocks);
}
int main(void) {
    conntrack_init(); dropped_packets(); full_table(); nat_ports();
    puts("PASS native connection tracking: dropped packets leave no entry (reject answers, later hooks, ICMP errors), a full table keeps answered and established flows and takes new ones, bounded NAT port search");
    return 0;
}
