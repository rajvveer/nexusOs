/* eBPF maps and socket-filter programs (abi3b).
 *
 * bpf(2) commands handled here (ebpf_call; every bpf command needs CAP_BPF or CAP_SYS_ADMIN, Linux with
 * kernel.unprivileged_bpf_disabled = 2 as Debian ships it):
 *   BPF_MAP_CREATE (BPF_MAP_TYPE_HASH, BPF_MAP_TYPE_ARRAY; flags BPF_F_NO_PREALLOC for hashes, BPF_F_NUMA_NODE with
 *   node 0; no BTF), BPF_MAP_LOOKUP_ELEM, BPF_MAP_UPDATE_ELEM (BPF_ANY/NOEXIST/EXIST), BPF_MAP_DELETE_ELEM,
 *   BPF_MAP_GET_NEXT_KEY, BPF_MAP_LOOKUP_AND_DELETE_ELEM (hash), and BPF_PROG_LOAD of BPF_PROG_TYPE_SOCKET_FILTER.
 *   A map fd is "anon_inode:bpf-map", a program fd "anon_inode:bpf-prog" (both O_CLOEXEC, as Linux). Arrays are
 *   preallocated and zeroed; hash maps keep max_entries preallocated slots (E2BIG when full). A map lives while an fd or
 *   a program refers to it; a program while an fd or a socket it is attached to does.
 * Programs run on AF_UNIX datagram and seqpacket sockets they are attached to (SO_ATTACH_BPF; SO_DETACH_BPF /
 * SO_DETACH_FILTER, ipc.c), once per message the socket receives: the return value is the number of bytes kept (0 drops
 * the message, as Linux sk_filter on unix_dgram_sendmsg). The context is a struct __sk_buff whose len is the message
 * length (the other fields are 0, cb[] is scratch).
 *
 * Verifier (Linux check semantics, simplified): every path is followed (a conditional jump on a value the verifier
 * knows takes one branch only; constants are tracked exactly, other scalars as an unsigned range that conditional
 * jumps against constants, AND, shifts and division narrow), up to 1,000,000 processed instructions (E2BIG). Register
 * types: scalar, context, map pointer, map value (offset range), map value or NULL (until a NULL check), stack pointer.
 * Rules: no read of an uninitialised register or stack byte; memory access only through a context field (reads of len
 * .. hash, cb[] writable), the 512-byte stack at constant offsets, or a map value whose whole access range is inside
 * value_size; pointer arithmetic only ALU64 ADD/SUB of a scalar whose range is known (|offset| < 2^29) to a stack or map
 * value pointer; no pointer stored into a map, compared on a OR_NULL pointer except against 0, or returned; helpers
 * map_lookup/update/delete_elem, ktime_get_ns, get_prandom_u32, get_smp_processor_id, get_numa_node_id,
 * ktime_get_boot_ns, ktime_get_coarse_ns (others EINVAL "invalid func"); LD_ABS/LD_IND (r6 = context); atomics on stack
 * and map values; no unreachable instruction; the last instruction exits or jumps. Malformed programs are EINVAL, rule
 * violations EACCES with the reason in the log buffer (log_level 1+; log_size >= 128). Not supported: bpf-to-bpf calls,
 * kfuncs, BTF, tail calls, packet pointers (data/data_end), ISA v4 sign-extending loads and gotol.
 * The interpreter checks every memory access again at run time (stack, context, the program's maps' values) and stops
 * a program that leaves them (returns 0): the verifier makes that unreachable. Locking: the big kernel lock. */
#include "native.h"
#include "uaccess.h"
#include "random.h"
#include "../../kernel/string.h"

struct ebpf_insn { uint8_t code, regs; int16_t off; int32_t imm; };
#define NIL 0xFFFFFFFFU
#define MAP_HASH 1U
#define MAP_ARRAY 2U
#define MAP_LIMIT (64ULL << 20)           /* one map's memory */
#define PROG_INSNS 65536U
#define PROG_MAPS 64U
#define STACK_BYTES 512
#define COMPLEXITY 1000000ULL
#define MAX_VAR_OFF (1LL << 29)

/* ======================= maps ======================= */
struct ebpf_map {
    unsigned refs; uint32_t id, type, key_size, value_size, max_entries, flags, stride;
    uint8_t* data; uint64_t bytes;                 /* one arena block */
    uint8_t* values; uint8_t* keys; uint32_t* links; uint32_t* buckets;
    uint32_t bucket_count, free_head, used;
};
static uint32_t object_ids = 1;
static void map_put(struct ebpf_map* m) {
    if (!m || --m->refs) return;
    if (m->data) arena_free((uint64_t)m->data, m->bytes);
    kfree(m, sizeof(*m));
}
static uint8_t* array_slot(struct ebpf_map* m, const void* key) {
    uint32_t i; memcpy(&i, key, 4); return i < m->max_entries ? m->values + (uint64_t)i * m->stride : NULL;
}
static uint32_t hash_bucket(const struct ebpf_map* m, const void* key) {
    const uint8_t* k = key; uint32_t h = 2166136261U;
    for (uint32_t i = 0; i < m->key_size; i++) { h ^= k[i]; h *= 16777619U; }
    return h & (m->bucket_count - 1);
}
static uint32_t hash_find(const struct ebpf_map* m, const void* key, uint32_t* previous) {
    uint32_t before = NIL;
    for (uint32_t s = m->buckets[hash_bucket(m, key)]; s != NIL; before = s, s = m->links[s])
        if (!memcmp(m->keys + (uint64_t)s * m->key_size, key, m->key_size)) { if (previous) *previous = before; return s; }
    return NIL;
}
static uint8_t* map_lookup(struct ebpf_map* m, const void* key) {
    if (m->type == MAP_ARRAY) return array_slot(m, key);
    uint32_t s = hash_find(m, key, NULL); return s == NIL ? NULL : m->values + (uint64_t)s * m->stride;
}
static int map_update(struct ebpf_map* m, const void* key, const void* value, uint64_t flags) {
    if (flags > 2) return -22;   /* BPF_ANY, BPF_NOEXIST, BPF_EXIST (no BPF_F_LOCK: no spin locks here) */
    if (m->type == MAP_ARRAY) {
        uint8_t* slot = array_slot(m, key); if (!slot) return -7;   /* E2BIG */
        if (flags == 1) return -17;                              /* array elements always exist */
        memcpy(slot, value, m->value_size); return 0;
    }
    uint32_t s = hash_find(m, key, NULL);
    if (s != NIL) { if (flags == 1) return -17; memcpy(m->values + (uint64_t)s * m->stride, value, m->value_size); return 0; }
    if (flags == 2) return -2;
    if (m->free_head == NIL) return -7;
    s = m->free_head; m->free_head = m->links[s];
    memcpy(m->keys + (uint64_t)s * m->key_size, key, m->key_size);
    memcpy(m->values + (uint64_t)s * m->stride, value, m->value_size);
    uint32_t b = hash_bucket(m, key); m->links[s] = m->buckets[b]; m->buckets[b] = s; m->used++;
    return 0;
}
static int map_delete(struct ebpf_map* m, const void* key, void* value_out) {
    if (m->type == MAP_ARRAY) return -22;
    uint32_t before, s = hash_find(m, key, &before); if (s == NIL) return -2;
    if (value_out) memcpy(value_out, m->values + (uint64_t)s * m->stride, m->value_size);
    if (before == NIL) m->buckets[hash_bucket(m, key)] = m->links[s]; else m->links[before] = m->links[s];
    memset(m->values + (uint64_t)s * m->stride, 0, m->stride);
    m->links[s] = m->free_head; m->free_head = s; m->used--;
    return 0;
}
static int map_next_key(struct ebpf_map* m, const void* key, void* next) {
    if (m->type == MAP_ARRAY) {
        uint32_t i = 0; if (key) memcpy(&i, key, 4);
        uint32_t n = !key || i >= m->max_entries ? 0 : i + 1;
        if (n >= m->max_entries) return -2;
        memcpy(next, &n, 4); return 0;
    }
    uint32_t bucket = 0, s = NIL;
    if (key && (s = hash_find(m, key, NULL)) != NIL) {
        if (m->links[s] != NIL) { memcpy(next, m->keys + (uint64_t)m->links[s] * m->key_size, m->key_size); return 0; }
        bucket = hash_bucket(m, key) + 1;
    }
    for (; bucket < m->bucket_count; bucket++)
        if (m->buckets[bucket] != NIL) { memcpy(next, m->keys + (uint64_t)m->buckets[bucket] * m->key_size, m->key_size); return 0; }
    return -2;
}
/* map descriptors */
static int64_t object_io(void* o, const struct iovec64* v, unsigned c, uint64_t t, bool w, uint64_t f) { (void)o; (void)v; (void)c; (void)t; (void)w; (void)f; return -22; }
static int object_ioctl(void* o, uint64_t c, uint64_t a, uint64_t f) { (void)o; (void)c; (void)a; (void)f; return -25; }
static uint32_t object_ready(void* o) { (void)o; return 0; }
static void* object_source(void* o) { return o; }
static void map_release(void* o) { map_put(o); }
static void map_stat(void* o, struct linux_stat* st) {
    struct ebpf_map* m = o; memset(st, 0, sizeof(*st)); st->dev = 14; st->ino = 0x100000000ULL + m->id; st->nlink = 1; st->mode = 0600; st->block_size = 4096;
}
static const struct object_operations map_operations = {object_io, object_ioctl, object_ready, object_source, map_release, map_stat};
static struct ebpf_map* map_of(uint32_t fd) { struct open_file* f = fd_lookup(fd); return f ? fd_object(f, &map_operations) : NULL; }

static int map_create(const uint8_t* attr) {
    uint32_t type, key_size, value_size, max_entries, flags, numa, btf_key, btf_value, btf_vmlinux, ifindex;
    memcpy(&type, attr, 4); memcpy(&key_size, attr + 4, 4); memcpy(&value_size, attr + 8, 4); memcpy(&max_entries, attr + 12, 4);
    memcpy(&flags, attr + 16, 4); memcpy(&numa, attr + 24, 4); memcpy(&ifindex, attr + 44, 4);
    memcpy(&btf_key, attr + 52, 4); memcpy(&btf_value, attr + 56, 4); memcpy(&btf_vmlinux, attr + 60, 4);
    for (unsigned i = 0; i < 16; i++) {   /* map_name: [A-Za-z0-9_.], NUL-terminated within 16 bytes */
        char c = (char)attr[28 + i]; if (!c) break;
        if (i == 15) return -22;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.')) return -22;
    }
    if (ifindex || btf_key || btf_value || btf_vmlinux) return -22;   /* no device offload, no BTF */
    if (type != MAP_HASH && type != MAP_ARRAY) return -22;
    if (flags & ~((type == MAP_HASH ? 1U : 0U) | 4U)) return -22;   /* BPF_F_NO_PREALLOC (hash), BPF_F_NUMA_NODE */
    if ((flags & 4) && numa) return -22;                              /* one node */
    if (!value_size || !max_entries || !key_size) return -22;
    if (type == MAP_ARRAY && key_size != 4) return -22;
    if (key_size > STACK_BYTES) return -7;                            /* Linux: keys come from the program stack */
    if (value_size > (1U << 20)) return -7;
    uint32_t stride = (value_size + 7) & ~7U, buckets = 1;
    if (type == MAP_HASH) { while (buckets < max_entries && buckets < (1U << 30)) buckets <<= 1; }
    uint64_t bytes = (uint64_t)stride * max_entries;
    if (type == MAP_HASH) bytes += (uint64_t)key_size * max_entries + 4ULL * max_entries + 4ULL * buckets;
    if (bytes > MAP_LIMIT) return -12;
    struct ebpf_map* m = kalloc(sizeof(*m)); if (!m) return -12;
    memset(m, 0, sizeof(*m));
    m->data = (uint8_t*)arena_alloc(bytes); if (!m->data) { kfree(m, sizeof(*m)); return -12; }   /* zeroed */
    m->bytes = bytes; m->refs = 1; m->type = type; m->key_size = key_size; m->value_size = value_size; m->max_entries = max_entries;
    m->flags = flags; m->stride = stride; m->values = m->data;
    if (type == MAP_HASH) {
        m->keys = m->values + (uint64_t)stride * max_entries; m->links = (uint32_t*)(m->keys + (uint64_t)key_size * max_entries);
        m->buckets = m->links + max_entries; m->bucket_count = buckets;
        for (uint32_t i = 0; i < buckets; i++) m->buckets[i] = NIL;
        for (uint32_t i = 0; i < max_entries; i++) m->links[i] = i + 1 < max_entries ? i + 1 : NIL;
        m->free_head = 0;
    }
    m->id = object_ids++; if (object_ids > 0x7FFFFFFFU) object_ids = 1;
    int fd = fd_create_object(&map_operations, m, 2 | 0x80000, "anon_inode:bpf-map");
    if (fd < 0) map_put(m);
    return fd;
}
/* lookup / update / delete / next_key / lookup_and_delete (attr: map_fd, key, value or next_key, flags) */
static int map_element(uint64_t command, const uint8_t* attr) {
    uint32_t fd; uint64_t key_address, value_address, flags;
    memcpy(&fd, attr, 4); memcpy(&key_address, attr + 8, 8); memcpy(&value_address, attr + 16, 8); memcpy(&flags, attr + 24, 8);
    struct ebpf_map* m = map_of(fd); if (!m) return -9;
    if ((command == 1 || command == 3 || command == 4 || command == 21) && flags) return -22;
    if (command == 21 && m->type != MAP_HASH) return -95;   /* ENOTSUPP-like: arrays have no delete */
    m->refs++;   /* (copies from user memory may fault and sleep) */
    uint8_t* key = kalloc(m->key_size); uint8_t* value = kalloc(m->value_size > m->key_size ? m->value_size : m->key_size);
    int result = 0;
    if (!key || !value) { result = -12; goto done; }
    if (command != 4 || key_address) {
        if (!key_address || !accessible(key_address, m->key_size, false) || copy_from_user(key, (const void*)key_address, m->key_size)) { result = -14; goto done; }
    }
    switch (command) {
    case 1: case 21: {   /* LOOKUP_ELEM, LOOKUP_AND_DELETE_ELEM */
        if (!value_address || !accessible(value_address, m->value_size, true)) { result = -14; goto done; }
        if (command == 21) { result = map_delete(m, key, value); if (result) goto done; }
        else { uint8_t* slot = map_lookup(m, key); if (!slot) { result = -2; goto done; } memcpy(value, slot, m->value_size); }
        if (copy_to_user((void*)value_address, value, m->value_size)) result = -14;
        break;
    }
    case 2:   /* UPDATE_ELEM */
        if (!value_address || !accessible(value_address, m->value_size, false) || copy_from_user(value, (const void*)value_address, m->value_size)) { result = -14; goto done; }
        result = map_update(m, key, value, flags); break;
    case 3: result = map_delete(m, key, NULL); break;   /* DELETE_ELEM */
    case 4:   /* GET_NEXT_KEY */
        if (!value_address || !accessible(value_address, m->key_size, true)) { result = -14; goto done; }
        result = map_next_key(m, key_address ? key : NULL, value);
        if (!result && copy_to_user((void*)value_address, value, m->key_size)) result = -14;
        break;
    }
done:
    if (key) kfree(key, m->key_size);
    if (value) kfree(value, m->value_size > m->key_size ? m->value_size : m->key_size);
    map_put(m); return result;
}

/* ======================= programs ======================= */
struct ebpf_prog {
    unsigned refs; uint32_t id, type, count; bool packet_access;
    struct ebpf_map* maps[PROG_MAPS]; unsigned map_count;
    struct ebpf_insn insns[];
};
static uint64_t prog_bytes(uint32_t count) { return sizeof(struct ebpf_prog) + (uint64_t)count * sizeof(struct ebpf_insn); }
static void prog_put(struct ebpf_prog* p) {
    if (!p || --p->refs) return;
    for (unsigned i = 0; i < p->map_count; i++) map_put(p->maps[i]);
    uint64_t bytes = prog_bytes(p->count);
    if (bytes > 2016) arena_free((uint64_t)p, bytes); else kfree(p, bytes);
}
static void prog_release(void* o) { prog_put(o); }
static void prog_stat(void* o, struct linux_stat* st) {
    struct ebpf_prog* p = o; memset(st, 0, sizeof(*st)); st->dev = 14; st->ino = 0x200000000ULL + p->id; st->nlink = 1; st->mode = 0600; st->block_size = 4096;
}
static const struct object_operations prog_operations = {object_io, object_ioctl, object_ready, object_source, prog_release, prog_stat};

/* ---- verifier ---- */
enum { NOT_INIT, SCALAR, CTX, MAP_PTR, MAP_VALUE, MAP_VALUE_OR_NULL, STACK_PTR };
struct vreg { uint8_t type, map; uint16_t pad; uint32_t id; int64_t omin, omax; uint64_t umin, umax; };
struct vstate { uint32_t pc; struct vreg r[11]; uint8_t stack[STACK_BYTES]; struct vreg spill[STACK_BYTES / 8]; };   /* stack: 0 invalid, 1 data, 2 spilled register */
struct verifier {
    struct ebpf_prog* p; uint8_t* visited; uint64_t processed; uint32_t next_id;
    struct vstate* pending; unsigned pending_count, pending_capacity;
    int error; char message[200];
};
static void fail(struct verifier* v, int error, const char* text, uint32_t pc, int64_t a, int64_t b) {
    if (v->error) return;
    v->error = error;
    char number[24]; unsigned n = 0; const char* t = text;
    while (*t && n < sizeof(v->message) - 40) {
        if (t[0] == '%' && (t[1] == 'a' || t[1] == 'b')) {
            int64_t x = t[1] == 'a' ? a : b; unsigned k = 0;
            if (x < 0) { v->message[n++] = '-'; x = -x; }
            number64((uint64_t)x, number); while (number[k] && n < sizeof(v->message) - 30) v->message[n++] = number[k++];
            t += 2; continue;
        }
        v->message[n++] = *t++;
    }
    const char* tail = " (insn "; while (*tail) v->message[n++] = *tail++;
    number64(pc, number); for (unsigned k = 0; number[k]; k++) v->message[n++] = number[k];
    v->message[n++] = ')'; v->message[n++] = '\n'; v->message[n] = 0;
}
static bool known(const struct vreg* r) { return r->type == SCALAR && r->umin == r->umax; }
static void set_known(struct vreg* r, uint64_t value) { memset(r, 0, sizeof(*r)); r->type = SCALAR; r->umin = r->umax = value; }
static void set_unknown(struct vreg* r, uint64_t max) { memset(r, 0, sizeof(*r)); r->type = SCALAR; r->umin = 0; r->umax = max; }
static bool is_pointer(const struct vreg* r) { return r->type >= CTX; }
static bool push_state(struct verifier* v, const struct vstate* s) {
    if (v->pending_count == v->pending_capacity) {
        unsigned capacity = v->pending_capacity ? v->pending_capacity * 2 : 8;
        if (capacity > 1024) { fail(v, -7, "too many branches pending", s->pc, 0, 0); return false; }
        struct vstate* grown = (void*)arena_alloc((uint64_t)capacity * sizeof(struct vstate));
        if (!grown) { fail(v, -12, "out of memory", s->pc, 0, 0); return false; }
        if (v->pending) { memcpy(grown, v->pending, (uint64_t)v->pending_count * sizeof(struct vstate)); arena_free((uint64_t)v->pending, (uint64_t)v->pending_capacity * sizeof(struct vstate)); }
        v->pending = grown; v->pending_capacity = capacity;
    }
    v->pending[v->pending_count++] = *s; return true;
}
/* scalar ALU on ranges: exact for constants, conservative otherwise */
static uint64_t alu_value(unsigned op, uint64_t a, uint64_t b, bool wide, int16_t off) {
    unsigned shift = (unsigned)b & (wide ? 63 : 31);
    if (!wide) { a = (uint32_t)a; b = (uint32_t)b; }
    uint64_t v;
    switch (op) {
    case 0x00: v = a + b; break;
    case 0x10: v = a - b; break;
    case 0x20: v = a * b; break;
    case 0x30:
        if (off == 1) { int64_t sa = wide ? (int64_t)a : (int32_t)a, sb = wide ? (int64_t)b : (int32_t)b;
                        v = !sb ? 0 : (sb == -1 ? (uint64_t)-sa : (uint64_t)(sa / sb)); }   /* SDIV (ISA v4) */
        else v = b ? a / b : 0; break;
    case 0x40: v = a | b; break;
    case 0x50: v = a & b; break;
    case 0x60: v = a << shift; break;
    case 0x70: v = a >> shift; break;
    case 0x80: v = -a; break;
    case 0x90:
        if (off == 1) { int64_t sa = wide ? (int64_t)a : (int32_t)a, sb = wide ? (int64_t)b : (int32_t)b;
                        v = !sb ? (uint64_t)sa : (sb == -1 ? 0 : (uint64_t)(sa % sb)); }   /* SMOD */
        else v = b ? a % b : a; break;
    case 0xA0: v = a ^ b; break;
    case 0xB0: v = b; break;
    default: v = wide ? (uint64_t)((int64_t)a >> shift) : (uint64_t)(uint32_t)((int32_t)(uint32_t)a >> shift); break;   /* ARSH */
    }
    return wide ? v : (uint32_t)v;
}
static void alu_range(struct vreg* d, unsigned op, const struct vreg* s, bool wide, int16_t off) {
    if (known(d) && known(s)) { set_known(d, alu_value(op, d->umin, s->umin, wide, off)); return; }
    if (!wide && (d->umax > 0xFFFFFFFFULL || s->umax > 0xFFFFFFFFULL)) { set_unknown(d, 0xFFFFFFFFULL); return; }   /* (truncated operands) */
    uint64_t lo = 0, hi = ~0ULL, amin = d->umin, amax = d->umax, bmin = s->umin, bmax = s->umax;
    bool signed_op = off == 1;
    if (!signed_op) switch (op) {
    case 0x00: if (amax + bmax >= amax) { lo = amin + bmin; hi = amax + bmax; } break;
    case 0x10: if (amin >= bmax) { lo = amin - bmax; hi = amax - bmin; } break;
    case 0x20: if (amax < (1ULL << 32) && bmax < (1ULL << 32)) { lo = amin * bmin; hi = amax * bmax; } break;
    case 0x30: if (known(s) && bmin) { lo = amin / bmin; hi = amax / bmin; } break;
    case 0x50: hi = amax < bmax ? amax : bmax; break;
    case 0x60: if (known(s) && bmin < 64 && (amax << bmin) >> bmin == amax) { lo = amin << bmin; hi = amax << bmin; } break;
    case 0x70: if (known(s) && bmin < 64) { lo = amin >> bmin; hi = amax >> bmin; } break;
    case 0x90: if (known(s) && bmin) { hi = amax < bmin ? amax : bmin - 1; lo = amax < bmin ? amin : 0; } break;
    default: break;
    }
    if (!wide && hi > 0xFFFFFFFFULL) { lo = 0; hi = 0xFFFFFFFFULL; }
    set_unknown(d, hi); d->umin = lo;
}
static int stack_access(struct verifier* v, struct vstate* s, const struct vreg* base, int16_t off, unsigned size, bool write, uint32_t pc, int64_t* at_out) {
    if (base->omin != base->omax) { fail(v, -13, "variable stack access", pc, 0, 0); return -1; }
    int64_t at = base->omin + off;
    if (at < -STACK_BYTES || at + (int64_t)size > 0) { fail(v, -13, "invalid stack off=%a size=%b", pc, at, size); return -1; }
    if (!write) for (unsigned k = 0; k < size; k++) if (!s->stack[STACK_BYTES + at + k]) { fail(v, -13, "invalid read from stack off %a+%b", pc, at, k); return -1; }
    *at_out = at; return 0;
}
static void stack_write(struct vstate* s, int64_t at, unsigned size, const struct vreg* value) {
    unsigned first = (unsigned)(STACK_BYTES + at);
    for (unsigned slot = first / 8; slot <= (first + size - 1) / 8; slot++)   /* a partial write kills a spilled register */
        if (s->stack[slot * 8] == 2) for (unsigned k = 0; k < 8; k++) s->stack[slot * 8 + k] = 1;
    if (value && size == 8 && !(first & 7)) { for (unsigned k = 0; k < 8; k++) s->stack[first + k] = 2; s->spill[first / 8] = *value; return; }
    for (unsigned k = 0; k < size; k++) s->stack[first + k] = 1;
}
static bool ctx_field(int64_t at, unsigned size, bool write) {   /* struct __sk_buff: len .. hash (no packet pointers) */
    if (at < 0 || at + size > 72 || (at & (size - 1))) return false;
    if (write) return size == 4 && at >= 48 && at < 68;   /* cb[0..4] */
    return true;
}
/* a load/store through `base` with insn offset `off`; *loaded receives the value type of a load */
static int memory_access(struct verifier* v, struct vstate* s, unsigned regno, int16_t off, unsigned size, bool write, const struct vreg* stored, struct vreg* loaded, uint32_t pc) {
    const struct vreg* base = &s->r[regno];
    switch (base->type) {
    case STACK_PTR: {
        int64_t at; if (stack_access(v, s, base, off, size, write, pc, &at)) return -1;
        if (write) { stack_write(s, at, size, stored && is_pointer(stored) ? stored : NULL); if (stored && is_pointer(stored) && (size != 8 || ((STACK_BYTES + at) & 7))) { fail(v, -13, "partial spill of a pointer", pc, 0, 0); return -1; } }
        else if (loaded) {
            unsigned first = (unsigned)(STACK_BYTES + at);
            if (s->stack[first] == 2) {
                if (size == 8 && !(first & 7)) *loaded = s->spill[first / 8];
                else { fail(v, -13, "partial read of a spilled pointer", pc, 0, 0); return -1; }
            } else set_unknown(loaded, size == 8 ? ~0ULL : (1ULL << (8 * size)) - 1);
        }
        return 0;
    }
    case MAP_VALUE: {
        const struct ebpf_map* m = v->p->maps[base->map];
        if (base->omin + off < 0 || base->omax + off + (int64_t)size > (int64_t)m->value_size) {
            fail(v, -13, "invalid access to map value, value_size=%a off=%b", pc, m->value_size, base->omin < 0 || base->omin + off < 0 ? base->omin + off : base->omax + off); return -1;
        }
        if (write && stored && is_pointer(stored)) { fail(v, -13, "pointer stored into a map value (leaks addr)", pc, 0, 0); return -1; }
        if (loaded) set_unknown(loaded, size == 8 ? ~0ULL : (1ULL << (8 * size)) - 1);
        return 0;
    }
    case CTX:
        if (base->omin || base->omax) { fail(v, -13, "dereference of modified ctx ptr", pc, 0, 0); return -1; }
        if (!ctx_field(off, size, write)) { fail(v, -13, "invalid bpf_context access off=%a size=%b", pc, off, size); return -1; }
        if (write && stored && is_pointer(stored)) { fail(v, -13, "pointer stored into the context", pc, 0, 0); return -1; }
        if (loaded) set_unknown(loaded, size == 8 ? ~0ULL : (1ULL << (8 * size)) - 1);
        return 0;
    default:
        fail(v, -13, base->type == MAP_VALUE_OR_NULL ? "invalid mem access 'map_value_or_null'" : base->type == NOT_INIT ? "R%a !read_ok" : "invalid mem access 'scalar'", pc, regno, 0);
        return -1;
    }
}
/* a helper's memory argument: `size` readable bytes at `r` (key or value) */
static int helper_memory(struct verifier* v, struct vstate* s, unsigned regno, unsigned size, uint32_t pc) {
    const struct vreg* r = &s->r[regno];
    if (r->type == STACK_PTR) { int64_t at; return stack_access(v, s, r, 0, size, false, pc, &at); }
    if (r->type == MAP_VALUE) return memory_access(v, s, regno, 0, size, false, NULL, NULL, pc);
    fail(v, -13, "R%a type=%b expected=fp or map_value", pc, regno, r->type); return -1;
}
static int check_call(struct verifier* v, struct vstate* s, int32_t func, uint32_t pc) {
    struct vreg* r = s->r;
    switch (func) {
    case 1: case 2: case 3: {   /* map_lookup_elem, map_update_elem, map_delete_elem */
        if (r[1].type != MAP_PTR) { fail(v, -13, "R1 type=%a expected=map_ptr", pc, r[1].type, 0); return -1; }
        const struct ebpf_map* m = v->p->maps[r[1].map];
        if (helper_memory(v, s, 2, m->key_size, pc)) return -1;
        if (func == 2) {
            if (helper_memory(v, s, 3, m->value_size, pc)) return -1;
            if (r[4].type != SCALAR) { fail(v, -13, "R4 !read_ok", pc, 0, 0); return -1; }
        }
        uint8_t map = r[1].map;
        for (unsigned k = 1; k <= 5; k++) memset(&r[k], 0, sizeof(r[k]));
        if (func == 1) { memset(&r[0], 0, sizeof(r[0])); r[0].type = MAP_VALUE_OR_NULL; r[0].map = map; r[0].id = ++v->next_id; }
        else set_unknown(&r[0], ~0ULL);
        return 0;
    }
    case 5: case 7: case 8: case 42: case 125: case 160: {   /* ktime_get_ns, get_prandom_u32, get_smp_processor_id, get_numa_node_id, ktime_get_boot_ns, ktime_get_coarse_ns */
        for (unsigned k = 1; k <= 5; k++) memset(&r[k], 0, sizeof(r[k]));
        set_unknown(&r[0], func == 7 ? 0xFFFFFFFFULL : func == 8 ? MAX_CPUS - 1 : func == 42 ? 0 : ~0ULL);
        return 0;
    }
    }
    fail(v, -22, "invalid func unknown#%a", pc, func, 0); return -1;
}
/* refine `r` (a scalar) for "r OP k" being `taken` (64-bit unsigned compares); false when impossible */
static bool refine(struct vreg* r, unsigned op, uint64_t k, bool taken) {
    uint64_t lo = r->umin, hi = r->umax;
    switch (op) {
    case 0x10: if (taken) lo = hi = k; else if (lo == hi && lo == k) return false; else { if (lo == k) lo++; if (hi == k) hi--; } break;   /* JEQ */
    case 0x50: if (!taken) lo = hi = k; else if (lo == hi && lo == k) return false; else { if (lo == k) lo++; if (hi == k) hi--; } break;   /* JNE */
    case 0x20: if (taken) { if (k == ~0ULL) return false; if (lo < k + 1) lo = k + 1; } else if (hi > k) hi = k; break;   /* JGT */
    case 0x30: if (taken) { if (lo < k) lo = k; } else { if (!k) return false; if (hi > k - 1) hi = k - 1; } break;   /* JGE */
    case 0xA0: if (taken) { if (!k) return false; if (hi > k - 1) hi = k - 1; } else if (lo < k) lo = k; break;   /* JLT */
    case 0xB0: if (taken) { if (hi > k) hi = k; } else { if (k == ~0ULL) return false; if (lo < k + 1) lo = k + 1; } break;   /* JLE */
    default: return true;
    }
    if (lo > hi) return false;
    r->umin = lo; r->umax = hi; return true;
}
static int verify(struct verifier* v) {
    struct ebpf_prog* p = v->p; uint32_t count = p->count;
    /* structure: opcodes, registers, jump targets, LD_IMM64 pairs */
    for (uint32_t pc = 0; pc < count; pc++) {
        const struct ebpf_insn* i = &p->insns[pc];
        unsigned cls = i->code & 7, dst = i->regs & 15, src = i->regs >> 4, op = i->code & 0xF0;
        if (dst > 10 || src > 10) { fail(v, -22, "invalid register", pc, 0, 0); return v->error; }
        if (i->code == 0x18) {   /* LD_IMM64 */
            if (pc + 1 >= count || p->insns[pc + 1].code || p->insns[pc + 1].regs || p->insns[pc + 1].off) { fail(v, -22, "invalid ld_imm64", pc, 0, 0); return v->error; }
            if (src > 2 || i->off) { fail(v, -22, "unsupported ld_imm64 source", pc, 0, 0); return v->error; }
            if (dst == 10) { fail(v, -13, "frame pointer is read only", pc, 0, 0); return v->error; }
            pc++; continue;
        }
        bool ok = true;
        switch (cls) {
        case 0: ok = (i->code == 0x20 || i->code == 0x28 || i->code == 0x30 || i->code == 0x40 || i->code == 0x48 || i->code == 0x50) && !dst && !i->off && (i->code & 0x40 || !src); break;   /* LD_ABS / LD_IND */
        case 1: ok = (i->code & 0xE0) == 0x60 && !i->imm; break;                    /* LDX MEM */
        case 2: ok = (i->code & 0xE0) == 0x60 && !src; break;                       /* ST MEM */
        case 3: ok = ((i->code & 0xE0) == 0x60 && !i->imm) || ((i->code & 0xE0) == 0xC0 && (((i->code >> 3) & 3) == 0 || ((i->code >> 3) & 3) == 3)); break;   /* STX MEM, ATOMIC W/DW */
        case 4: case 7:
            if (op > 0xD0) ok = false;
            else if (op == 0xD0) ok = !src && !i->off && (i->imm == 16 || i->imm == 32 || i->imm == 64) && (cls == 4 || !(i->code & 8));
            else if (op == 0xB0) ok = (i->code & 8) ? (!i->imm && (i->off == 0 || ((i->off == 8 || i->off == 16 || i->off == 32) && !(cls == 4 && i->off == 32)))) : (!src && !i->off);
            else if (op == 0x30 || op == 0x90) ok = (i->off == 0 || i->off == 1) && ((i->code & 8) ? !i->imm : !src);
            else if (op == 0x80) ok = !(i->code & 8) && !src && !i->off && !i->imm;
            else ok = !i->off && ((i->code & 8) ? !i->imm : !src);
            if (ok && !(i->code & 8) && (op == 0x30 || op == 0x90) && !i->imm) { fail(v, -22, "div by zero", pc, 0, 0); return v->error; }
            if (ok && !(i->code & 8) && (op == 0x60 || op == 0x70 || op == 0xC0) && (uint32_t)i->imm >= (cls == 7 ? 64U : 32U)) { fail(v, -22, "invalid shift %a", pc, i->imm, 0); return v->error; }
            if (ok && dst == 10) { fail(v, -13, "frame pointer is read only", pc, 0, 0); return v->error; }
            break;
        case 5: case 6:
            if (op == 0x90) ok = i->code == 0x95 && !i->regs && !i->off && !i->imm;
            else if (op == 0x80) { ok = i->code == 0x85 && !dst && !i->off; if (ok && src) { fail(v, -22, "bpf-to-bpf calls and kfuncs are not supported", pc, 0, 0); return v->error; } }
            else if (op == 0x00) ok = i->code == 0x05 && !i->regs && !i->imm;
            else ok = op <= 0xD0 && op != 0x80 && ((i->code & 8) ? !i->imm : !src);
            if (ok && op != 0x80 && op != 0x90) {   /* inside the program, never into the second half of an LD_IMM64 */
                int64_t target = (int64_t)pc + 1 + i->off;
                if (target < 0 || target >= count || (target > 0 && p->insns[target - 1].code == 0x18)) { fail(v, -22, "jump out of range from insn %a to %b", pc, pc, target); return v->error; }
            }
            break;
        }
        if (!ok) { fail(v, -22, "invalid insn code %a", pc, i->code, 0); return v->error; }
    }
    if (count && p->insns[count - 1].code != 0x95 && p->insns[count - 1].code != 0x05) { fail(v, -22, "last insn is not an exit or jmp", count - 1, 0, 0); return v->error; }
    /* paths */
    struct vstate* s = (void*)arena_alloc(sizeof(struct vstate)); if (!s) return -12;
    s->pc = 0; s->r[1].type = CTX; s->r[10].type = STACK_PTR;
    if (!push_state(v, s)) { arena_free((uint64_t)s, sizeof(*s)); return v->error; }
    while (!v->error && v->pending_count) {
        *s = v->pending[--v->pending_count];
        for (;;) {
            uint32_t pc = s->pc;
            if (++v->processed > COMPLEXITY) { fail(v, -7, "BPF program is too large. Processed %a insn", pc, (int64_t)v->processed, 0); break; }
            const struct ebpf_insn* i = &p->insns[pc]; v->visited[pc] = 1;
            unsigned cls = i->code & 7, dst = i->regs & 15, src = i->regs >> 4, op = i->code & 0xF0;
            struct vreg* d = &s->r[dst];
            if (i->code == 0x18) {
                v->visited[pc + 1] = 1;
                memset(d, 0, sizeof(*d));
                if (src == 0) set_known(d, (uint32_t)i->imm | (uint64_t)(uint32_t)p->insns[pc + 1].imm << 32);
                else if (src == 1) { d->type = MAP_PTR; d->map = (uint8_t)i->imm; }
                else { d->type = MAP_VALUE; d->map = (uint8_t)i->imm; d->omin = d->omax = p->insns[pc + 1].imm; }
                s->pc += 2; continue;
            }
            if (cls == 0) {   /* LD_ABS / LD_IND: r0 = packet bytes */
                if (s->r[6].type != CTX || s->r[6].omin || s->r[6].omax) { fail(v, -22, "at the time of BPF_LD_ABS|IND R6 != pointer to skb", pc, 0, 0); break; }
                if ((i->code & 0x40) && s->r[src].type != SCALAR) { fail(v, -13, "R%a !read_ok", pc, src, 0); break; }
                p->packet_access = true;
                for (unsigned k = 1; k <= 5; k++) memset(&s->r[k], 0, sizeof(s->r[k]));
                unsigned size = (i->code >> 3) & 3; set_unknown(&s->r[0], size == 0 ? 0xFFFFFFFFULL : size == 1 ? 0xFFFF : 0xFF);
                s->pc++; continue;
            }
            if (cls == 1 || cls == 2 || cls == 3) {
                unsigned sz = (i->code >> 3) & 3, size = sz == 0 ? 4 : sz == 1 ? 2 : sz == 2 ? 1 : 8;
                if (cls == 1) {
                    if (s->r[src].type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, src, 0); break; }
                    struct vreg value; memset(&value, 0, sizeof(value));
                    if (memory_access(v, s, src, i->off, size, false, NULL, &value, pc)) break;
                    if (dst == 10) { fail(v, -13, "frame pointer is read only", pc, 0, 0); break; }
                    s->r[dst] = value;
                } else if (cls == 2) {
                    if (d->type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, dst, 0); break; }
                    struct vreg value; set_known(&value, (uint64_t)(int64_t)i->imm);
                    if (memory_access(v, s, dst, i->off, size, true, &value, NULL, pc)) break;
                } else if ((i->code & 0xE0) == 0x60) {
                    if (d->type == NOT_INIT || s->r[src].type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, s->r[src].type == NOT_INIT ? src : dst, 0); break; }
                    struct vreg value = s->r[src];
                    if (memory_access(v, s, dst, i->off, size, true, &value, NULL, pc)) break;
                } else {   /* ATOMIC */
                    int32_t aop = i->imm; bool fetch = aop & 1;
                    if (aop != 0x00 && aop != 0x01 && aop != 0x40 && aop != 0x41 && aop != 0x50 && aop != 0x51 && aop != 0xA0 && aop != 0xA1 && aop != 0xE1 && aop != 0xF1) { fail(v, -22, "invalid atomic operation", pc, 0, 0); break; }
                    if (d->type == NOT_INIT || s->r[src].type != SCALAR) { fail(v, -13, "R%a !read_ok", pc, src, 0); break; }
                    if (aop == 0xF1 && s->r[0].type != SCALAR) { fail(v, -13, "R0 !read_ok", pc, 0, 0); break; }
                    if (d->type != STACK_PTR && d->type != MAP_VALUE) { fail(v, -13, "atomic access to %a not allowed", pc, d->type, 0); break; }
                    if (memory_access(v, s, dst, i->off, size, false, NULL, NULL, pc) || memory_access(v, s, dst, i->off, size, true, &s->r[src], NULL, pc)) break;
                    if (aop == 0xF1) set_unknown(&s->r[0], size == 8 ? ~0ULL : 0xFFFFFFFFULL);
                    else if (fetch) set_unknown(&s->r[src], size == 8 ? ~0ULL : 0xFFFFFFFFULL);
                }
                s->pc++; continue;
            }
            if (cls == 4 || cls == 7) {
                bool wide = cls == 7;
                if (op == 0xD0) {
                    if (d->type != SCALAR) { fail(v, -13, "R%a byte swap of a %b", pc, dst, d->type); break; }
                    uint64_t mask = i->imm == 64 ? ~0ULL : (1ULL << i->imm) - 1;
                    if (known(d)) {
                        uint64_t x = d->umin, y = 0;
                        if (!wide && !(i->code & 8)) y = x & mask;   /* TO_LE on little endian: truncate */
                        else for (int b = 0; b < i->imm / 8; b++) y |= ((x >> (8 * b)) & 0xFF) << (i->imm - 8 - 8 * b);
                        set_known(d, y);
                    } else set_unknown(d, mask);
                    s->pc++; continue;
                }
                if (op == 0xB0) {
                    if (i->code & 8) {
                        if (s->r[src].type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, src, 0); break; }
                        if (i->off) {   /* MOVSX */
                            if (s->r[src].type != SCALAR) { fail(v, -13, "R%a sign extension of a pointer", pc, src, 0); break; }
                            if (known(&s->r[src])) { uint64_t x = s->r[src].umin; int64_t y = i->off == 8 ? (int8_t)x : i->off == 16 ? (int16_t)x : (int32_t)x; set_known(d, wide ? (uint64_t)y : (uint32_t)y); }
                            else set_unknown(d, wide ? ~0ULL : 0xFFFFFFFFULL);
                        } else if (wide) *d = s->r[src];
                        else {
                            if (is_pointer(&s->r[src])) { fail(v, -13, "R%a partial copy of pointer", pc, src, 0); break; }
                            if (known(&s->r[src])) set_known(d, (uint32_t)s->r[src].umin); else if (s->r[src].umax <= 0xFFFFFFFFULL) { *d = s->r[src]; } else set_unknown(d, 0xFFFFFFFFULL);
                        }
                    } else set_known(d, wide ? (uint64_t)(int64_t)i->imm : (uint32_t)i->imm);
                    s->pc++; continue;
                }
                if (d->type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, dst, 0); break; }
                struct vreg operand;
                if (op == 0x80) set_known(&operand, 0);
                else if (i->code & 8) { operand = s->r[src]; if (operand.type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, src, 0); break; } }
                else set_known(&operand, wide ? (uint64_t)(int64_t)i->imm : (uint32_t)i->imm);
                if (is_pointer(d) || is_pointer(&operand)) {
                    bool add = op == 0x00, sub = op == 0x10;
                    if (!wide) { fail(v, -13, "R%a 32-bit pointer arithmetic prohibited", pc, dst, 0); break; }
                    if (is_pointer(d) && is_pointer(&operand)) { fail(v, -13, "R%a pointer -= pointer prohibited", pc, dst, 0); break; }
                    if (!(add || (sub && is_pointer(d)))) { fail(v, -13, "R%a pointer arithmetic with %b operator prohibited", pc, dst, op >> 4); break; }
                    struct vreg pointer = is_pointer(d) ? *d : operand, scalar = is_pointer(d) ? operand : *d;
                    if (pointer.type != STACK_PTR && pointer.type != MAP_VALUE) { fail(v, -13, "R%a pointer arithmetic on %b prohibited", pc, dst, pointer.type); break; }
                    if (known(&scalar)) {   /* a constant: signed (fp + -8) */
                        int64_t c = (int64_t)scalar.umin;
                        if (c <= -MAX_VAR_OFF || c >= MAX_VAR_OFF) { fail(v, -13, "R%a pointer arithmetic with value %b out of range", pc, dst, c); break; }
                        if (add) { pointer.omin += c; pointer.omax += c; } else { pointer.omin -= c; pointer.omax -= c; }
                    } else {
                        if (scalar.umax > (uint64_t)MAX_VAR_OFF) { fail(v, -13, "R%a math between %b pointer and register with unbounded value is not allowed", pc, dst, pointer.type); break; }
                        if (add) { pointer.omin += (int64_t)scalar.umin; pointer.omax += (int64_t)scalar.umax; }
                        else { pointer.omin -= (int64_t)scalar.umax; pointer.omax -= (int64_t)scalar.umin; }
                    }
                    if (pointer.omin <= -MAX_VAR_OFF || pointer.omax >= MAX_VAR_OFF) { fail(v, -13, "R%a value is out of range", pc, dst, 0); break; }
                    *d = pointer; s->pc++; continue;
                }
                alu_range(d, op, &operand, wide, i->off);
                s->pc++; continue;
            }
            /* JMP / JMP32 */
            if (i->code == 0x95) {
                if (s->r[0].type != SCALAR) { fail(v, -13, s->r[0].type == NOT_INIT ? "R0 !read_ok" : "R0 leaks addr as return value", pc, 0, 0); }
                break;   /* the path ends */
            }
            if (i->code == 0x85) { if (check_call(v, s, i->imm, pc)) break; s->pc++; continue; }
            if (op == 0x00) { s->pc = pc + 1 + (uint32_t)(int32_t)i->off; continue; }
            if (d->type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, dst, 0); break; }
            struct vreg operand;
            if (i->code & 8) { operand = s->r[src]; if (operand.type == NOT_INIT) { fail(v, -13, "R%a !read_ok", pc, src, 0); break; } }
            else set_known(&operand, cls == 5 ? (uint64_t)(int64_t)i->imm : (uint32_t)i->imm);
            uint32_t target = pc + 1 + (uint32_t)(int32_t)i->off;
            struct vstate* other = NULL;   /* the taken branch, when possible */
            bool take = true, fall = true;
            if (d->type == MAP_VALUE_OR_NULL || operand.type == MAP_VALUE_OR_NULL) {
                if (cls != 5 || d->type != MAP_VALUE_OR_NULL || !known(&operand) || operand.umin || (op != 0x10 && op != 0x50)) { fail(v, -13, "R%a pointer comparison prohibited", pc, dst, 0); break; }
                uint32_t id = d->id;
                if (!push_state(v, s)) break;
                other = &v->pending[v->pending_count - 1]; other->pc = target;
                for (unsigned k = 0; k < 11; k++) {   /* JEQ: taken = NULL; JNE: taken = non-NULL */
                    if (other->r[k].type == MAP_VALUE_OR_NULL && other->r[k].id == id) { if (op == 0x10) set_known(&other->r[k], 0); else { other->r[k].type = MAP_VALUE; other->r[k].id = 0; } }
                    if (s->r[k].type == MAP_VALUE_OR_NULL && s->r[k].id == id) { if (op == 0x10) { s->r[k].type = MAP_VALUE; s->r[k].id = 0; } else set_known(&s->r[k], 0); }
                }
                for (unsigned k = 0; k < STACK_BYTES / 8; k++) {
                    if (other->spill[k].type == MAP_VALUE_OR_NULL && other->spill[k].id == id) { if (op == 0x10) set_known(&other->spill[k], 0); else { other->spill[k].type = MAP_VALUE; other->spill[k].id = 0; } }
                    if (s->spill[k].type == MAP_VALUE_OR_NULL && s->spill[k].id == id) { if (op == 0x10) { s->spill[k].type = MAP_VALUE; s->spill[k].id = 0; } else set_known(&s->spill[k], 0); }
                }
                s->pc++; continue;
            }
            if (is_pointer(d) || is_pointer(&operand)) { take = fall = true; }   /* privileged: compared, not refined */
            else if (known(d) && known(&operand)) {
                uint64_t a = d->umin, b = operand.umin;
                if (cls == 6) { a = (uint32_t)a; b = (uint32_t)b; }
                int64_t sa = cls == 6 ? (int64_t)(int32_t)a : (int64_t)a, sb = cls == 6 ? (int64_t)(int32_t)b : (int64_t)b;
                bool t;
                switch (op) {
                case 0x10: t = a == b; break; case 0x20: t = a > b; break; case 0x30: t = a >= b; break; case 0x40: t = (a & b) != 0; break;
                case 0x50: t = a != b; break; case 0x60: t = sa > sb; break; case 0x70: t = sa >= sb; break; case 0xA0: t = a < b; break;
                case 0xB0: t = a <= b; break; case 0xC0: t = sa < sb; break; default: t = sa <= sb; break;
                }
                take = t; fall = !t;
            }
            if (take && fall && cls == 5 && d->type == SCALAR && known(&operand)) {
                struct vreg tr = *d, fr = *d;
                take = refine(&tr, op, operand.umin, true); fall = refine(&fr, op, operand.umin, false);
                if (take) { if (!push_state(v, s)) break; other = &v->pending[v->pending_count - 1]; other->pc = target; other->r[dst] = tr; }
                if (fall) { *d = fr; s->pc++; continue; }
                break;
            }
            if (take && fall) { if (!push_state(v, s)) break; v->pending[v->pending_count - 1].pc = target; s->pc++; continue; }
            if (take) { s->pc = target; continue; }
            s->pc++;
        }
    }
    arena_free((uint64_t)s, sizeof(*s));
    if (!v->error) for (uint32_t pc = 0; pc < count; pc++) if (!v->visited[pc]) { fail(v, -22, "unreachable insn %a", pc, pc, 0); break; }
    return v->error;
}

/* ---- the interpreter ---- */
struct run {
    const struct ebpf_prog* p; uint64_t stack[STACK_BYTES / 8]; uint32_t skb[24];
    uint64_t length; int (*read)(void* cookie, uint64_t offset, void* out, unsigned size); void* cookie;
};
static bool reachable(const struct run* x, uint64_t a, unsigned size, bool write) {
    if (a >= (uint64_t)x->stack && a + size <= (uint64_t)x->stack + sizeof(x->stack)) return true;
    if (a >= (uint64_t)x->skb && a + size <= (uint64_t)x->skb + sizeof(x->skb)) return !write || (a >= (uint64_t)&x->skb[12] && a + size <= (uint64_t)&x->skb[17]);
    for (unsigned k = 0; k < x->p->map_count; k++) {
        const struct ebpf_map* m = x->p->maps[k];
        if (a >= (uint64_t)m->values && a + size <= (uint64_t)m->values + (uint64_t)m->stride * m->max_entries) return true;
    }
    return false;
}
static bool program_map(const struct run* x, uint64_t pointer) {
    for (unsigned k = 0; k < x->p->map_count; k++) if ((uint64_t)x->p->maps[k] == pointer) return true;
    return false;
}
static uint64_t load_value(uint64_t a, unsigned size) {
    switch (size) { case 1: return *(volatile uint8_t*)a; case 2: return *(volatile uint16_t*)a; case 4: return *(volatile uint32_t*)a; default: return *(volatile uint64_t*)a; }
}
static void store_value(uint64_t a, unsigned size, uint64_t v) {
    switch (size) { case 1: *(volatile uint8_t*)a = (uint8_t)v; break; case 2: *(volatile uint16_t*)a = (uint16_t)v; break; case 4: *(volatile uint32_t*)a = (uint32_t)v; break; default: *(volatile uint64_t*)a = v; break; }
}
static uint64_t violations;   /* run-time checks that stopped a program (the verifier makes them unreachable) */
static uint64_t stop(const char* why) { (void)why; violations++; return 0; }
static uint64_t execute(struct run* x) {
    const struct ebpf_prog* p = x->p; uint64_t r[11] = {0};
    r[1] = (uint64_t)x->skb; r[10] = (uint64_t)x->stack + sizeof(x->stack);
    uint64_t steps = 0;
    for (uint32_t pc = 0; pc < p->count; pc++) {
        if (++steps > COMPLEXITY) return stop("step limit");
        const struct ebpf_insn* i = &p->insns[pc];
        unsigned cls = i->code & 7, dst = i->regs & 15, src = i->regs >> 4, op = i->code & 0xF0;
        switch (cls) {
        case 0: {
            if (i->code == 0x18) {
                uint64_t lo = (uint32_t)i->imm, hi = (uint32_t)p->insns[pc + 1].imm;
                if (src == 0) r[dst] = lo | hi << 32;
                else if (src == 1) r[dst] = (uint64_t)p->maps[i->imm];
                else r[dst] = (uint64_t)p->maps[i->imm]->values + (uint64_t)(int64_t)p->insns[pc + 1].imm;
                pc++; break;
            }
            unsigned sz = (i->code >> 3) & 3, size = sz == 0 ? 4 : sz == 1 ? 2 : 1;
            uint64_t at = (uint64_t)(uint32_t)i->imm + ((i->code & 0x40) ? (uint32_t)r[src] : 0);
            uint8_t bytes[4] = {0};
            if (at > 0xFFFFFFFFULL || at + size > x->length || !x->read || x->read(x->cookie, at, bytes, size)) return 0;   /* out of the packet: exit with 0 */
            r[0] = size == 4 ? (uint64_t)bytes[0] << 24 | (uint64_t)bytes[1] << 16 | (uint64_t)bytes[2] << 8 | bytes[3] : size == 2 ? (uint64_t)bytes[0] << 8 | bytes[1] : bytes[0];
            break;
        }
        case 1: case 2: case 3: {
            unsigned sz = (i->code >> 3) & 3, size = sz == 0 ? 4 : sz == 1 ? 2 : sz == 2 ? 1 : 8;
            uint64_t a = (cls == 1 ? r[src] : r[dst]) + (uint64_t)(int64_t)i->off;
            if (!reachable(x, a, size, cls != 1)) return stop("memory");
            if (cls == 1) r[dst] = load_value(a, size);
            else if (cls == 2) store_value(a, size, (uint64_t)(int64_t)i->imm);
            else if ((i->code & 0xE0) == 0x60) store_value(a, size, r[src]);
            else {
                int32_t aop = i->imm; uint64_t old = load_value(a, size), v = r[src], next = old;
                switch (aop & ~1) {
                case 0x00: next = old + v; break; case 0x40: next = old | v; break; case 0x50: next = old & v; break; case 0xA0: next = old ^ v; break;
                case 0xE0: next = v; break;
                default: { uint64_t expect = size == 4 ? (uint32_t)r[0] : r[0]; if ((size == 4 ? (uint32_t)old : old) == expect) next = v; r[0] = old; break; }
                }
                store_value(a, size, next);
                if ((aop & 1) && aop != 0xF1) r[src] = old;
            }
            break;
        }
        case 4: case 7: {
            bool wide = cls == 7;
            if (op == 0xD0) {
                uint64_t x0 = r[dst], y = 0; uint64_t mask = i->imm == 64 ? ~0ULL : (1ULL << i->imm) - 1;
                if (!wide && !(i->code & 8)) y = x0 & mask;
                else for (int b = 0; b < i->imm / 8; b++) y |= ((x0 >> (8 * b)) & 0xFF) << (i->imm - 8 - 8 * b);
                r[dst] = y; break;
            }
            if (op == 0xB0 && (i->code & 8) && i->off) { uint64_t v = r[src]; int64_t y = i->off == 8 ? (int8_t)v : i->off == 16 ? (int16_t)v : (int32_t)v; r[dst] = wide ? (uint64_t)y : (uint32_t)y; break; }
            uint64_t b = (i->code & 8) ? r[src] : wide ? (uint64_t)(int64_t)i->imm : (uint32_t)i->imm;
            r[dst] = alu_value(op, r[dst], b, wide, i->off);
            break;
        }
        default: {   /* JMP / JMP32 */
            if (i->code == 0x95) return r[0];
            if (i->code == 0x85) {
                uint64_t result = 0;
                switch (i->imm) {
                case 1: case 2: case 3: {
                    if (!program_map(x, r[1])) return stop("map");
                    struct ebpf_map* m = (struct ebpf_map*)r[1];
                    if (!reachable(x, r[2], m->key_size, false)) return stop("key");
                    if (i->imm == 1) result = (uint64_t)map_lookup(m, (const void*)r[2]);
                    else if (i->imm == 2) { if (!reachable(x, r[3], m->value_size, false)) return stop("value"); result = (uint64_t)(int64_t)map_update(m, (const void*)r[2], (const void*)r[3], r[4]); }
                    else result = (uint64_t)(int64_t)map_delete(m, (const void*)r[2], NULL);
                    break;
                }
                case 5: case 125: case 160: result = native_clock_ns(); break;
                case 7: result = get_random_u32(); break;
                case 8: result = cpu_self()->index; break;
                default: result = 0; break;   /* get_numa_node_id */
                }
                r[0] = result; r[1] = r[2] = r[3] = r[4] = r[5] = 0;
                break;
            }
            if (op == 0x00) { pc += (uint32_t)(int32_t)i->off; break; }
            uint64_t a = r[dst], b = (i->code & 8) ? r[src] : cls == 5 ? (uint64_t)(int64_t)i->imm : (uint32_t)i->imm;
            if (cls == 6) { a = (uint32_t)a; b = (uint32_t)b; }
            int64_t sa = cls == 6 ? (int64_t)(int32_t)a : (int64_t)a, sb = cls == 6 ? (int64_t)(int32_t)b : (int64_t)b;
            bool t;
            switch (op) {
            case 0x10: t = a == b; break; case 0x20: t = a > b; break; case 0x30: t = a >= b; break; case 0x40: t = (a & b) != 0; break;
            case 0x50: t = a != b; break; case 0x60: t = sa > sb; break; case 0x70: t = sa >= sb; break; case 0xA0: t = a < b; break;
            case 0xB0: t = a <= b; break; case 0xC0: t = sa < sb; break; default: t = sa <= sb; break;
            }
            if (t) pc += (uint32_t)(int32_t)i->off;
            break;
        }
        }
    }
    return stop("fell off the end");
}

/* ---- BPF_PROG_LOAD (socket filters) ---- */
static int log_out(uint64_t buffer, uint32_t size, const char* text) {
    if (!buffer || !size) return 0;
    uint64_t n = strlen(text); if (n >= size) n = size - 1;
    if (!accessible(buffer, n + 1, true) || copy_to_user((void*)buffer, text, n)) return -14;
    return uput8(buffer + n, 0) ? -14 : 0;
}
int ebpf_prog_load(const uint8_t* attr) {
    uint32_t type, count, log_level, log_size, prog_flags, btf_fd, func_info_cnt, line_info_cnt;
    uint64_t insns, license, log_buf;
    memcpy(&type, attr, 4); memcpy(&count, attr + 4, 4); memcpy(&insns, attr + 8, 8); memcpy(&license, attr + 16, 8);
    memcpy(&log_level, attr + 24, 4); memcpy(&log_size, attr + 28, 4); memcpy(&log_buf, attr + 32, 8); memcpy(&prog_flags, attr + 44, 4);
    memcpy(&btf_fd, attr + 72, 4); memcpy(&func_info_cnt, attr + 88, 4); memcpy(&line_info_cnt, attr + 104, 4);
    if (type != 1) return -22;
    if (prog_flags & ~3U) return -22;   /* BPF_F_STRICT_ALIGNMENT, BPF_F_ANY_ALIGNMENT */
    if (btf_fd || func_info_cnt || line_info_cnt) return -22;   /* no BTF */
    if (log_level || log_buf || log_size) {   /* Linux bpf_vlog_init */
        if (log_size < 128 || log_size > 0x3FFFFFFFU || !log_level || !log_buf || (log_level & ~0x1FU)) return -22;
    }
    for (unsigned k = 0; k < 16; k++) {   /* prog_name */
        char c = (char)attr[48 + k]; if (!c) break;
        if (k == 15 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.')) return -22;
    }
    if (!count || count > PROG_INSNS) return -7;
    if (license) { char text[128]; int64_t n = strncpy_from_user(text, license, sizeof(text)); if (n < 0 && n != -36) return (int)n; }
    uint64_t bytes = prog_bytes(count);
    struct ebpf_prog* p = bytes > 2016 ? (void*)arena_alloc(bytes) : kalloc(bytes); if (!p) return -12;
    memset(p, 0, sizeof(*p)); p->count = count; p->type = type; p->refs = 1;
    if (!accessible(insns, (uint64_t)count * 8, false) || copy_from_user(p->insns, (const void*)insns, (uint64_t)count * 8)) { prog_put(p); return -14; }
    /* map references: LD_IMM64 with BPF_PSEUDO_MAP_FD / BPF_PSEUDO_MAP_VALUE take a map, the instruction keeps its index */
    for (uint32_t pc = 0; pc + 1 < count; pc++) {
        struct ebpf_insn* i = &p->insns[pc];
        if (i->code != 0x18) continue;
        unsigned src = i->regs >> 4;
        if (src == 1 || src == 2) {
            struct ebpf_map* m = map_of((uint32_t)i->imm);
            if (!m) { prog_put(p); return -9; }
            if (src == 2 && (m->type != MAP_ARRAY || p->insns[pc + 1].imm < 0 || (uint32_t)p->insns[pc + 1].imm >= m->value_size)) { prog_put(p); return -22; }
            unsigned k = 0; while (k < p->map_count && p->maps[k] != m) k++;
            if (k == p->map_count) { if (k == PROG_MAPS) { prog_put(p); return -7; } m->refs++; p->maps[p->map_count++] = m; }
            i->imm = (int32_t)k;
        } else if (src) { prog_put(p); return -22; }
        pc++;
    }
    struct verifier* v = kalloc(sizeof(*v)); uint8_t* visited = count > 2016 ? (uint8_t*)arena_alloc(count) : kalloc(count);
    if (!v || !visited) { if (v) kfree(v, sizeof(*v)); if (visited) { if (count > 2016) arena_free((uint64_t)visited, count); else kfree(visited, count); } prog_put(p); return -12; }
    memset(v, 0, sizeof(*v)); v->p = p; v->visited = visited;
    int error = verify(v);
    if (v->pending) arena_free((uint64_t)v->pending, (uint64_t)v->pending_capacity * sizeof(struct vstate));
    if (count > 2016) arena_free((uint64_t)visited, count); else kfree(visited, count);
    int logged = 0;
    if (error) logged = log_out(log_buf, log_size, v->message);
    else if (log_level) {
        char text[64] = "processed "; char number[24]; number64(v->processed, number); strcat(text, number); strcat(text, " insns\n");
        logged = log_out(log_buf, log_size, text);
    }
    kfree(v, sizeof(*v));
    if (error || logged) { prog_put(p); return error ? error : logged; }
    p->id = object_ids++; if (object_ids > 0x7FFFFFFFU) object_ids = 1;
    int fd = fd_create_object(&prog_operations, p, 2 | 0x80000, "anon_inode:bpf-prog");
    if (fd < 0) prog_put(p);
    return fd;
}
int ebpf_map_call(uint64_t command, const uint8_t* attr) {
    if (command == 0) return map_create(attr);
    return map_element(command, attr);
}
/* ---- sockets (ipc.c): SO_ATTACH_BPF takes a reference, the socket drops it on detach and close ---- */
void* ebpf_socket_prog(uint32_t fd, int* error) {
    struct open_file* f = fd_lookup(fd); if (!f) { *error = -9; return NULL; }
    struct ebpf_prog* p = fd_object(f, &prog_operations);
    if (!p || p->type != 1) { *error = -22; return NULL; }
    p->refs++; *error = 0; return p;
}
void ebpf_socket_prog_put(void* prog) { prog_put(prog); }
/* bytes of a message of `length` the filter keeps (0: drop) */
uint64_t ebpf_socket_filter(void* prog, uint64_t length, int (*read)(void* cookie, uint64_t offset, void* out, unsigned size), void* cookie) {
    struct ebpf_prog* p = prog; if (!p) return length;
    struct run x; memset(&x, 0, sizeof(x));
    x.p = p; x.length = length; x.read = read; x.cookie = cookie; x.skb[0] = (uint32_t)(length > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : length);
    p->refs++;
    uint64_t keep = execute(&x);
    prog_put(p);
    return keep < length ? keep : length;
}
/* ---- bpf(2), system call 321 ---- */
int64_t ebpf_call(struct registers* r) {
    uint64_t command = r->rdi, address = r->rsi, size = r->rdx;
    uint8_t attr[128]; memset(attr, 0, sizeof(attr));
    if (!size) return -22;
    if (size > 4096) return -7;   /* E2BIG */
    if (size > sizeof(attr)) {   /* Linux: bytes beyond what it knows must be zero */
        for (uint64_t i = sizeof(attr); i < size; i++) { if (!accessible(address + i, 1, false)) return -14; if (uget8(address + i)) return -7; }
        size = sizeof(attr);
    }
    if (!accessible(address, size, false) || copy_from_user(attr, (const void*)address, size)) return -14;
    struct credentials* c = credentials_current();
    if (!credentials_capable(c, NULL, 39) && !credentials_capable(c, NULL, 21)) return -1;   /* CAP_BPF, CAP_SYS_ADMIN: kernel.unprivileged_bpf_disabled = 2 */
    switch (command) {
    case 0: case 1: case 2: case 3: case 4: case 21: return ebpf_map_call(command, attr);   /* BPF_MAP_* */
    case 5: { uint32_t type; memcpy(&type, attr, 4); return type == 1 ? ebpf_prog_load(attr) : -22; }   /* BPF_PROG_LOAD: socket filters */
    default: return -22;
    }
}
