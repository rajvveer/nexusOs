/* bpf(2) for the cgroup v2 device controller (cont3, wave 3): what crun, runc and systemd load to limit a container's
 * devices - BPF_PROG_TYPE_CGROUP_DEVICE programs attached to a cgroup with BPF_CGROUP_DEVICE.
 *
 * Commands: BPF_PROG_LOAD (that program type, and BPF_PROG_TYPE_CGROUP_SKB without context access, which loads but attaches
 * nowhere: cilium/ebpf's feature probe; CAP_SYS_ADMIN or CAP_BPF, as with unprivileged_bpf_disabled=2),
 * BPF_PROG_ATTACH (BPF_F_ALLOW_MULTI, BPF_F_REPLACE; none = one program, replaced), BPF_PROG_DETACH, BPF_PROG_QUERY
 * (ids, ENOSPC with the needed count), BPF_PROG_GET_FD_BY_ID; everything else is EINVAL. A program fd is an anonymous
 * object ("anon_inode:bpf-prog"); attachments hold their own reference; a removed cgroup drops its programs.
 * Verifier: eBPF ALU/ALU64 (K and X sources, no END/CALL), JMP/JMP32 conditionals and JA with forward offsets only (so
 * every program terminates), EXIT, and LDX W/H/B from the context (r1, never written) at offsets 0..11 (struct
 * bpf_cgroup_dev_ctx: access_type = type | access << 16, major, minor). No stack, no maps, no helpers.
 * Enforcement (bpf_device_access): on opening a device node (read/write) and on mknod of one, every program attached to
 * the caller's cgroup and to each ancestor must return non-zero, else EPERM - Linux's ALLOW_MULTI hierarchy. Nothing
 * runs while no program is attached anywhere. Locking: the big kernel lock. */
#include "native.h"
#include "cgroup.h"
#include "uaccess.h"
#include "../../kernel/string.h"

struct bpf_insn { uint8_t code, regs; int16_t off; int32_t imm; };
struct bpf_prog { struct bpf_prog* next; unsigned refs; uint32_t id, count, type; struct bpf_insn insns[]; };   /* type: 15 device, 8 cgroup skb (load only) */
struct bpf_link { struct bpf_link* next; struct bpf_prog* prog; };
#define MAX_INSNS 4096
static struct bpf_prog* programs;   /* every live program (an fd or an attachment holds it) */
static uint32_t next_id = 1;
static unsigned attached;           /* attachments anywhere: 0 = the device check costs nothing */

void** cgroup_bpf_slot(struct cgroup* cg);
struct cgroup* cgroup_parent_of(struct cgroup* cg);
struct cgroup* task_cgroup(uint32_t tid);

static uint64_t prog_size(uint32_t count) { return sizeof(struct bpf_prog) + (uint64_t)count * sizeof(struct bpf_insn); }
static void prog_put(struct bpf_prog* p) {
    if (--p->refs) return;
    for (struct bpf_prog** link = &programs; *link; link = &(*link)->next) if (*link == p) { *link = p->next; break; }
    kfree(p, prog_size(p->count));
}
/* ---- the interpreter ---- */
static uint64_t run(const struct bpf_prog* p, const uint32_t ctx[3]) {
    uint64_t r[11] = {0};
    for (uint32_t pc = 0; pc < p->count; pc++) {
        const struct bpf_insn* i = &p->insns[pc];
        unsigned cls = i->code & 7, dst = i->regs & 15, src = i->regs >> 4;
        if (cls == 1) {   /* LDX MEM from the context */
            unsigned size = (i->code >> 3) & 3, at = (unsigned)i->off; uint32_t word = ctx[at / 4];
            r[dst] = size == 0 ? word : size == 1 ? (word >> (8 * (at & 2))) & 0xFFFF : (word >> (8 * (at & 3))) & 0xFF;
            continue;
        }
        if (cls == 4 || cls == 7) {   /* ALU (32-bit, zero-extended) / ALU64 */
            bool wide = cls == 7; uint64_t a = r[dst], b = (i->code & 8) ? r[src] : (uint64_t)(int64_t)i->imm, v;
            if (!wide) { a = (uint32_t)a; b = (uint32_t)b; }
            unsigned shift = (unsigned)b & (wide ? 63 : 31);
            switch (i->code & 0xF0) {
            case 0x00: v = a + b; break;
            case 0x10: v = a - b; break;
            case 0x20: v = a * b; break;
            case 0x30: v = b ? a / b : 0; break;   /* Linux: division by zero gives 0 */
            case 0x40: v = a | b; break;
            case 0x50: v = a & b; break;
            case 0x60: v = a << shift; break;
            case 0x70: v = a >> shift; break;
            case 0x80: v = -a; break;
            case 0x90: v = b ? a % b : a; break;   /* modulo by zero keeps dst */
            case 0xA0: v = a ^ b; break;
            case 0xB0: v = b; break;
            default: v = wide ? (uint64_t)((int64_t)a >> shift) : (uint64_t)(uint32_t)((int32_t)(uint32_t)a >> shift); break;   /* ARSH */
            }
            r[dst] = wide ? v : (uint32_t)v;
            continue;
        }
        /* JMP / JMP32 */
        unsigned op = i->code & 0xF0;
        if (op == 0x90) return r[0];   /* EXIT */
        if (op == 0x00) { pc += (uint32_t)i->off; continue; }   /* JA */
        uint64_t a = r[dst], b = (i->code & 8) ? r[src] : (uint64_t)(int64_t)i->imm;
        if (cls == 6) { a = (uint32_t)a; b = (uint32_t)b; }
        int64_t sa = cls == 6 ? (int64_t)(int32_t)a : (int64_t)a, sb = cls == 6 ? (int64_t)(int32_t)b : (int64_t)b;
        bool taken;
        switch (op) {
        case 0x10: taken = a == b; break;
        case 0x20: taken = a > b; break;
        case 0x30: taken = a >= b; break;
        case 0x40: taken = (a & b) != 0; break;
        case 0x50: taken = a != b; break;
        case 0x60: taken = sa > sb; break;
        case 0x70: taken = sa >= sb; break;
        case 0xA0: taken = a < b; break;
        case 0xB0: taken = a <= b; break;
        case 0xC0: taken = sa < sb; break;
        default: taken = sa <= sb; break;   /* JSLE */
        }
        if (taken) pc += (uint32_t)i->off;
    }
    return 0;   /* fell off the end (the verifier forbids it): deny */
}
static int verify(const struct bpf_insn* insns, uint32_t count, bool context_loads) {
    bool context = context_loads;   /* r1 still holds the context: no earlier instruction wrote it (jumps only go forward) */
    for (uint32_t pc = 0; pc < count; pc++) {
        const struct bpf_insn* i = &insns[pc];
        unsigned cls = i->code & 7, dst = i->regs & 15, src = i->regs >> 4;
        if (dst > 10 || src > 10) return -22;
        if (cls == 1) {
            unsigned size = (i->code >> 3) & 3, bytes = size == 0 ? 4 : size == 1 ? 2 : 1;
            if ((i->code & 0xE0) != 0x60 || size == 3 || src != 1 || !context || dst == 10 || i->imm || i->off < 0 || i->off + bytes > 12 || (i->off % bytes)) return -22;
            if (dst == 1) context = false;
            continue;
        }
        if (cls == 4 || cls == 7) {
            unsigned op = i->code & 0xF0;
            if (op > 0xC0 || dst == 10) return -22;   /* r10 is read only */
            if (dst == 1) context = false;
            if (i->off) return -22;                                 /* ISA v4 sdiv/smod/movsx encodings: not here */
            if ((i->code & 8) ? i->imm : src) return -22;          /* reserved fields */
            if (op == 0x80 && (i->code & 8)) return -22;
            continue;
        }
        if (cls == 5 || cls == 6) {
            unsigned op = i->code & 0xF0;
            if (op == 0x90) { if (cls != 5 || i->code != 0x95 || i->regs || i->off || i->imm) return -22; continue; }
            if (op == 0x80 || op > 0xD0 || (op == 0x00 && cls != 5)) return -22;   /* no calls */
            if (op == 0x00 ? (i->regs || i->imm || (i->code & 8)) : (i->code & 8) ? i->imm != 0 : src != 0) return -22;   /* reserved fields */
            if (i->off < 0 || pc + 1 + (uint32_t)i->off >= count) return -22;      /* forward, inside the program */
            continue;
        }
        return -22;   /* LD (64-bit immediates, maps), ST, STX */
    }
    return count && (insns[count - 1].code == 0x95 || insns[count - 1].code == 0x05) ? 0 : -22;
}
/* ---- program descriptors ---- */
static int64_t object_io(void* o, const struct iovec64* v, unsigned c, uint64_t t, bool w, uint64_t f) { (void)o; (void)v; (void)c; (void)t; (void)w; (void)f; return -22; }
static int object_ioctl(void* o, uint64_t c, uint64_t a, uint64_t f) { (void)o; (void)c; (void)a; (void)f; return -25; }
static uint32_t object_ready(void* o) { (void)o; return 0; }
static void* object_source(void* o) { return o; }
static void object_release(void* o) { prog_put(o); }
static void object_stat(void* o, struct linux_stat* st) {
    struct bpf_prog* p = o; memset(st, 0, sizeof(*st)); st->dev = 14; st->ino = p->id; st->nlink = 1; st->mode = 0600; st->block_size = 4096;
}
static const struct object_operations prog_operations = {object_io, object_ioctl, object_ready, object_source, object_release, object_stat};
static struct bpf_prog* prog_of(uint32_t fd) { struct open_file* f = fd_lookup(fd); return f ? fd_object(f, &prog_operations) : NULL; }
static int prog_fd(struct bpf_prog* p) { p->refs++; int fd = fd_create_object(&prog_operations, p, 2 | 0x80000, "anon_inode:bpf-prog"); if (fd < 0) prog_put(p); return fd; }
static struct cgroup* cgroup_of(uint32_t fd) {
    struct proc_handle* handle = kernel_file_proc(fd_lookup(fd));
    return handle ? proc_cgroup_directory(handle) : NULL;
}
static bool privileged(void) { return credentials_capable(credentials_current(), NULL, 21) || credentials_capable(credentials_current(), NULL, 39); }

static int load(const uint8_t* attr) {
    uint32_t type, count; uint64_t address; memcpy(&type, attr, 4); memcpy(&count, attr + 4, 4); memcpy(&address, attr + 8, 8);
    if (!privileged()) return -1;
    /* BPF_PROG_TYPE_CGROUP_DEVICE; BPF_PROG_TYPE_CGROUP_SKB loads (without context access) but attaches nowhere: the
     * feature probe of cilium/ebpf (runc, systemd tools) loads "r0 = 0; exit" of that type before any device program */
    if (type != 15 && type != 8) return -22;
    if (!count || count > MAX_INSNS) return -22;
    struct bpf_prog* p = kalloc(prog_size(count)); if (!p) return -12;
    memset(p, 0, sizeof(*p)); p->count = count; p->type = type;
    if (!accessible(address, (uint64_t)count * 8, false) || copy_from_user(p->insns, (const void*)address, (uint64_t)count * 8)) { kfree(p, prog_size(count)); return -14; }
    int e = verify(p->insns, count, type == 15); if (e) { kfree(p, prog_size(count)); return e; }
    for (;;) {   /* ids cycle and skip live programs (never two with one id) */
        uint32_t id = next_id++; if (!next_id || next_id > 0x7FFFFFFFU) next_id = 1;
        if (!id) continue;
        bool used = false; for (struct bpf_prog* q = programs; q; q = q->next) if (q->id == id) { used = true; break; }
        if (!used) { p->id = id; break; }
    }
    p->refs = 0; p->next = programs; programs = p;
    p->refs = 1; int fd = prog_fd(p); prog_put(p);
    return fd;
}
static int attach(const uint8_t* attr, bool detach) {
    uint32_t target, prog_fd_number, type, flags, replace; memcpy(&target, attr, 4); memcpy(&prog_fd_number, attr + 4, 4);
    memcpy(&type, attr + 8, 4); memcpy(&flags, attr + 12, 4); memcpy(&replace, attr + 16, 4);
    if (!privileged()) return -1;
    if (type != 6) return -22;                        /* BPF_CGROUP_DEVICE */
    struct cgroup* cg = cgroup_of(target); if (!cg) return -9;
    struct bpf_link** slot = (struct bpf_link**)cgroup_bpf_slot(cg);
    struct bpf_prog* p = prog_of(prog_fd_number);
    if (!p) return -9;
    if (p->type != 15) return -22;   /* a cgroup skb program attaches nowhere here */
    p->refs++;   /* ours until the end of this call (nothing below sleeps, but the reference makes that irrelevant) */
    int result = 0;
    if (detach) {
        result = -2;
        for (struct bpf_link** link = slot; *link; link = &(*link)->next)
            if ((*link)->prog == p) { struct bpf_link* l = *link; *link = l->next; prog_put(l->prog); kfree(l, sizeof(*l)); attached--; result = 0; break; }
        prog_put(p); return result;
    }
    if ((flags & ~6u) || ((flags & 4) && !(flags & 2))) { prog_put(p); return -22; }   /* REPLACE needs ALLOW_MULTI */
    for (struct bpf_link* l = *slot; l; l = l->next) if (l->prog == p) { prog_put(p); return -17; }
    if (flags & 4) {   /* BPF_F_REPLACE: swap the program replace_bpf_fd names */
        struct bpf_prog* old = prog_of(replace); result = old ? -2 : -9;
        if (old) for (struct bpf_link* l = *slot; l; l = l->next) if (l->prog == old) { p->refs++; l->prog = p; prog_put(old); result = 0; break; }
        prog_put(p); return result;
    }
    struct bpf_link* l = kalloc(sizeof(*l)); if (!l) { prog_put(p); return -12; }   /* allocated first: ENOMEM never leaves the group open */
    l->prog = p; l->next = NULL;   /* (the reference taken above moves to the link) */
    if (!(flags & 2)) while (*slot) { struct bpf_link* old = *slot; *slot = old->next; prog_put(old->prog); kfree(old, sizeof(*old)); attached--; }   /* one program */
    struct bpf_link** end = slot; while (*end) end = &(*end)->next;
    *end = l; attached++;
    return 0;
}
static int query(uint8_t* attr, uint64_t address, uint64_t size) {
    uint32_t target, type, capacity; uint64_t ids; memcpy(&target, attr, 4); memcpy(&type, attr + 4, 4); memcpy(&ids, attr + 16, 8); memcpy(&capacity, attr + 24, 4);
    if (!credentials_capable(credentials_current(), NULL, 12)) return -1;   /* CAP_NET_ADMIN, as Linux */
    if (type != 6) return -22;
    if (size < 28) return -22;
    struct cgroup* cg = cgroup_of(target); if (!cg) return -9;
    /* the ids are copied into a kernel buffer first: a fault while writing them out may sleep, and a DETACH or rmdir
     * meanwhile would free links under the walk */
    uint32_t n = 0; struct bpf_link* first = *(struct bpf_link**)cgroup_bpf_slot(cg);
    for (struct bpf_link* l = first; l; l = l->next) n++;
    uint32_t flags = first ? 2 : 0, copy = ids && capacity ? (n < capacity ? n : capacity) : 0;
    uint32_t* buffer = copy ? kalloc((uint64_t)copy * 4) : NULL; if (copy && !buffer) return -12;
    uint32_t at = 0; for (struct bpf_link* l = first; l && at < copy; l = l->next) buffer[at++] = l->prog->id;
    int result = uput32(address + 12, flags) || uput32(address + 24, n) ? -14 : 0;
    for (uint32_t k = 0; !result && k < copy; k++) if (uput32(ids + k * 4ULL, buffer[k])) result = -14;
    if (buffer) kfree(buffer, (uint64_t)copy * 4);
    if (!result && ids && capacity && capacity < n) result = -28;
    return result;
}
static int by_id(const uint8_t* attr) {
    uint32_t id; memcpy(&id, attr, 4);
    if (!credentials_capable(credentials_current(), NULL, 21)) return -1;   /* CAP_SYS_ADMIN only, as Linux */
    for (struct bpf_prog* p = programs; p; p = p->next) if (p->id == id) return prog_fd(p);
    return -2;
}
int ebpf_map_call(uint64_t command, const uint8_t* attr);   /* ebpf.c (abi3b): maps */
int ebpf_prog_load(const uint8_t* attr);                     /* ebpf.c (abi3b): socket filter programs */
int64_t bpf_call(struct registers* r) {
    uint64_t command = r->rdi, address = r->rsi, size = r->rdx;
    uint8_t attr[128]; memset(attr, 0, sizeof(attr));
    if (!size) return -22;
    if (size > 4096) return -7;   /* E2BIG */
    uint64_t given = size;
    if (size > sizeof(attr)) {   /* Linux: bytes beyond what it knows must be zero */
        for (uint64_t i = sizeof(attr); i < size; i++) { if (!accessible(address + i, 1, false)) return -14; if (uget8(address + i)) return -7; }
        size = sizeof(attr);
    }
    if (!accessible(address, size, false) || copy_from_user(attr, (const void*)address, size)) return -14;
    if (!privileged()) return -1;   /* abi3b: kernel.unprivileged_bpf_disabled = 2 (Debian): every command needs CAP_BPF or CAP_SYS_ADMIN */
    switch (command) {
    case 0: case 1: case 2: case 3: case 4: case 21: return ebpf_map_call(command, attr);   /* abi3b: BPF_MAP_* (ebpf.c) */
    case 5: { uint32_t type; memcpy(&type, attr, 4); return type == 1 ? ebpf_prog_load(attr) : load(attr); }   /* BPF_PROG_LOAD (abi3b: socket filters in ebpf.c) */
    case 8: return attach(attr, false);                /* BPF_PROG_ATTACH */
    case 9: return attach(attr, true);                 /* BPF_PROG_DETACH */
    case 13: return by_id(attr);                       /* BPF_PROG_GET_FD_BY_ID */
    case 16: return query(attr, address, given);       /* BPF_PROG_QUERY */
    default: return -22;
    }
}
/* cgroup.c: a removed cgroup's programs */
void bpf_cgroup_release(void** slot) {
    struct bpf_link** link = (struct bpf_link**)slot;
    while (*link) { struct bpf_link* l = *link; *link = l->next; prog_put(l->prog); kfree(l, sizeof(*l)); attached--; }
}
/* type 1 block, 2 char; access 1 mknod, 2 read, 4 write: 0, or -1 (EPERM) when a program of the caller's cgroup or of
 * an ancestor denies it */
int bpf_device_access(unsigned type, uint32_t major, uint32_t minor, unsigned access) {
    if (!attached || !access) return 0;
    uint32_t ctx[3] = {type | access << 16, major, minor};
    for (struct cgroup* cg = task_cgroup(task_tid()); cg; cg = cgroup_parent_of(cg))
        for (struct bpf_link* l = *(struct bpf_link**)cgroup_bpf_slot(cg); l; l = l->next)
            if (!(run(l->prog, ctx) & 1)) return -1;   /* 1 allows, 0 denies */
    return 0;
}
/* Linux dev_t (new_encode_dev / huge encodings) of a device inode: block or char */
int bpf_device_access_dev(bool block, uint64_t rdev, unsigned access) {
    if (!attached) return 0;
    uint32_t major = (uint32_t)(((rdev >> 8) & 0xFFF) | ((rdev >> 32) & ~0xFFFULL)), minor = (uint32_t)((rdev & 0xFF) | ((rdev >> 12) & ~0xFFULL));
    return bpf_device_access(block ? 1 : 2, major, minor, access);
}
/* Linux dev_t of a NexusOS rdev (huge_encode_dev / old 16-bit encodings) */
int bpf_device_access_rdev(bool block, uint32_t rdev, unsigned access) {
    if (!attached) return 0;
    uint32_t major = (rdev >> 8) & 0xFFF, minor = (rdev & 0xFF) | ((rdev >> 12) & 0xFFF00);
    return bpf_device_access(block ? 1 : 2, major, minor, access);
}
