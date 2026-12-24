/* The remaining x86-64 system calls (kabi3, wave 3 ENOSYS audit). Each is implemented as Linux does it, or answers
 * the errno a Linux kernel without that feature gives (HANDOFF "Linux syscall table"):
 * getdents (old dirent layout), ustat, sysfs(2), sched_rr_get_interval, vhangup, init_module/finit_module/
 * delete_module (no loadable modules: EPERM without CAP_SYS_MODULE, then ENOEXEC / ENOENT), restart_syscall (EINTR:
 * no restart block is ever left behind), migrate_pages/move_pages (one NUMA node), set_robust_list/get_robust_list
 * with Linux's exit-time robust futex recovery (FUTEX_OWNER_DIED + wake), perf_event_open (no PMU: EACCES for the
 * unprivileged as Debian's perf_event_paranoid 3, ENOENT for privileged callers), process_vm_readv/writev, kcmp,
 * sched_setattr/getattr (SCHED_DEADLINE: EBUSY, no admission; utilization clamps: EOPNOTSUPP as !CONFIG_UCLAMP_TASK),
 * membarrier (IPIs through the TLB shootdown path: every targeted CPU executes a serializing interrupt),
 * process_madvise (hints), process_mrelease, set_mempolicy_home_node, map_shadow_stack (EOPNOTSUPP: no CET), the
 * futex2 calls futex_wake/futex_wait/futex_requeue, and the LSM syscalls (capability, yama, lockdown, landlock).
 * Locking: the big kernel lock. */
#include "native.h"
#include "uaccess.h"
#include "mount.h"
#include "../../kernel/string.h"

static int64_t sys(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct registers r; memset(&r, 0, sizeof(r));
    r.rax = nr; r.rdi = a; r.rsi = b; r.rdx = c; r.r10 = d; r.r8 = e; r.r9 = f;
    r.cs = USER_CS; r.ss = USER_DS; r.flags = 0x202; r.vector = IOURING_SYSCALL_VECTOR;
    native_dispatch(&r); return (int64_t)r.rax;
}
static bool capable(unsigned cap) { return credentials_capable(credentials_current(), NULL, cap); }
uint64_t space_root(struct address_space* space);   /* kernel.c */
void task_rseq_mark_process(void);                  /* process.c */

/* ---- getdents(2): linux_dirent {ino, off, reclen, name[], pad, type} from getdents64 ---- */
static int64_t getdents_call(uint64_t fd, uint64_t address, uint64_t count) {
    if (!fd_lookup(fd)) return -9;
    if (count > 0x7FFFFFFF) count = 0x7FFFFFFF;
    if (!accessible(address, count ? count : 1, true)) return -14;
    uint64_t ask = count > 65536 ? 65536 : count;
    uint64_t scratch = native_scratch_map(ask ? ask : 1); if ((int64_t)scratch < 0) return (int64_t)scratch;
    int64_t got = sys(217, fd, scratch, ask, 0, 0, 0);
    int64_t result = got; uint64_t out = 0, at = 0; int64_t resume = -1;
    uint8_t* entry = kalloc(512);
    if (!entry) result = -12;
    while (result >= 0 && at < (uint64_t)got) {
        uint8_t head[19]; if (copy_from_user(head, (const void*)(scratch + at), 19)) { result = -14; break; }
        uint64_t ino, off; uint16_t reclen; memcpy(&ino, head, 8); memcpy(&off, head + 8, 8); memcpy(&reclen, head + 16, 2);
        uint8_t type = head[18];
        if (reclen < 20 || at + reclen > (uint64_t)got) break;
        unsigned name = reclen - 19; if (name > 300) name = 300;
        memset(entry, 0, 512);
        if (copy_from_user(entry + 18, (const void*)(scratch + at + 19), name)) { result = -14; break; }
        unsigned length = strlen((char*)entry + 18);
        uint16_t outlen = (uint16_t)((18 + length + 2 + 7) & ~7U);
        if (out + outlen > count) { resume = (int64_t)(at ? 0 : -1); break; }
        memcpy(entry, &ino, 8); memcpy(entry + 8, &off, 8); memcpy(entry + 16, &outlen, 2); entry[outlen - 1] = type;
        if (copy_to_user((void*)(address + out), entry, outlen)) { result = -14; break; }
        out += outlen; at += reclen;
        resume = (int64_t)off;
    }
    if (result >= 0 && at < (uint64_t)got) {   /* entries that did not fit: the position goes back to the first of them */
        if (!out) result = -22;
        else sys(8, fd, (uint64_t)resume, 0, 0, 0, 0);
    }
    if (entry) kfree(entry, 512);
    native_scratch_unmap(scratch, ask ? ask : 1);
    return result < 0 ? result : (int64_t)out;
}
/* ---- ustat(2): the filesystem mounted from device `dev` ---- */
static int64_t ustat_call(uint32_t dev, uint64_t address) {
    unsigned major = (dev >> 8) & 0xFFF, minor = (dev & 0xFF) | ((dev >> 12) & 0xFFF00);
    char* text = kalloc(65536); if (!text) return -12;
    unsigned used = mount_proc_text(text, 65535, true); text[used] = 0;
    KPATH(point); bool found = false;
    for (char* line = text; *line && !found;) {
        char* end = line; while (*end && *end != '\n') end++;
        char* p = line; for (int field = 0; field < 2 && p < end; field++) { while (p < end && *p != ' ') p++; while (p < end && *p == ' ') p++; }
        unsigned ma = 0, mi = 0; while (p < end && *p >= '0' && *p <= '9') ma = ma * 10 + (unsigned)(*p++ - '0');
        if (p < end && *p == ':') { p++; while (p < end && *p >= '0' && *p <= '9') mi = mi * 10 + (unsigned)(*p++ - '0'); }
        if (ma == major && mi == minor) {
            while (p < end && *p == ' ') p++; while (p < end && *p != ' ') p++; while (p < end && *p == ' ') p++;   /* skip root */
            unsigned n = 0; while (p < end && *p != ' ' && n + 1 < FAT32_PATH_MAX) point[n++] = *p++;
            point[n] = 0; found = n > 0;
        }
        line = *end ? end + 1 : end;
    }
    kfree(text, 65536);
    if (!found) return -22;
    uint64_t scratch = native_scratch_map(4096); if ((int64_t)scratch < 0) return (int64_t)scratch;
    int64_t error = copy_to_user((void*)scratch, point, strlen(point) + 1) ? -14 : sys(137, scratch, scratch + 1024, 0, 0, 0, 0);
    uint64_t values[10] = {0};
    if (!error && copy_from_user(values, (const void*)(scratch + 1024), 80)) error = -14;
    native_scratch_unmap(scratch, 4096);
    if (error) return error;
    struct { int32_t tfree; uint32_t pad; uint64_t tinode; char fname[6], fpack[6]; uint32_t pad2; } u = {0};
    u.tfree = (int32_t)values[3]; u.tinode = values[6];   /* struct statfs: f_bfree, f_ffree */
    return copy_to_user((void*)address, &u, sizeof(u)) ? -14 : 0;
}
/* ---- sysfs(2): the filesystem types of /proc/filesystems ---- */
static const char* const fs_types[] = {"ext4", "ext3", "ext2", "vfat", "msdos", "exfat", "iso9660", "fuse", "fuseblk",
    "proc", "sysfs", "tmpfs", "devtmpfs", "devpts", "mqueue", "cgroup2"};
#define FS_TYPES (sizeof(fs_types) / sizeof(fs_types[0]))
static int64_t sysfs_call(int32_t option, uint64_t a1, uint64_t a2) {
    if (option == 1) {
        char name[64]; int64_t n = strncpy_from_user(name, a1, sizeof(name)); if (n < 0) return n;
        for (unsigned i = 0; i < FS_TYPES; i++) if (!strcmp(name, fs_types[i])) return i;
        return -22;
    }
    if (option == 2) {
        if (a1 >= FS_TYPES) return -22;
        return copy_to_user((void*)a2, fs_types[a1], strlen(fs_types[a1]) + 1) ? -14 : 0;
    }
    if (option == 3) return FS_TYPES;
    return -22;
}
/* ---- sched_rr_get_interval(2) ---- */
static int64_t rr_interval_call(int32_t pid, uint64_t address) {
    if (pid < 0) return -22;
    int64_t policy = sys(145, (uint64_t)(int64_t)pid, 0, 0, 0, 0, 0); if (policy < 0) return policy;
    policy &= ~0x40000000LL;   /* SCHED_RESET_ON_FORK */
    uint64_t ns = policy == 1 ? 0 : policy == 2 ? 100000000ULL : 4000000ULL;   /* FIFO 0, RR 100 ms, fair: a slice */
    int64_t ts[2] = {(int64_t)(ns / 1000000000ULL), (int64_t)(ns % 1000000000ULL)};
    return copy_to_user((void*)address, ts, 16) ? -14 : 0;
}
/* ---- modules: none can be loaded into this kernel ---- */
static int64_t init_module_call(uint64_t image, uint64_t length, uint64_t params) {
    if (!capable(16) || kernel_lockdown_active()) return -1;   /* CAP_SYS_MODULE */
    char text[4]; int64_t n = strncpy_from_user(text, params, sizeof(text)); if (n < 0) return n;
    uint8_t magic[4];
    if (length < 4 || !accessible(image, length, false) || copy_from_user(magic, (const void*)image, 4)) return length < 4 ? -8 : -14;
    return -8;   /* ENOEXEC: not a module this kernel can load */
}
static int64_t finit_module_call(int32_t fd, uint64_t params, uint32_t flags) {
    if (!capable(16) || kernel_lockdown_active()) return -1;
    if (flags & ~7U) return -22;   /* IGNORE_MODVERSIONS, IGNORE_VERMAGIC, COMPRESSED_FILE */
    struct open_file* f = fd_lookup((uint64_t)(int64_t)fd); if (!f) return -9;
    if ((fd_status_flags(f) & 3) == 1) return -9;
    char text[4]; int64_t n = strncpy_from_user(text, params, sizeof(text)); if (n < 0) return n;
    return -8;
}
static int64_t delete_module_call(uint64_t name_address, uint32_t flags) {
    (void)flags;
    if (!capable(16)) return -1;
    char name[64]; int64_t n = strncpy_from_user(name, name_address, sizeof(name)); if (n < 0) return n;
    return n >= (int64_t)sizeof(name) ? -2 : -2;   /* ENOENT: no such module */
}
/* ---- NUMA page placement (one node) ---- */
static int nodes_check(uint64_t mask, uint64_t maxnode, bool* only0) {
    *only0 = true;
    if (!mask || !maxnode) return 0;
    if (maxnode - 1 > 4096 * 8) return -22;
    uint64_t words = (maxnode - 1 + 63) / 64;
    for (uint64_t i = 0; i < words; i++) {
        uint64_t w; if (copy_from_user(&w, (const void*)(mask + i * 8), 8)) return -14;
        if (i == words - 1 && (maxnode - 1) % 64) w &= (1ULL << ((maxnode - 1) % 64)) - 1;
        if (i ? w : (w & ~1ULL)) *only0 = false;
    }
    return 0;
}
static int target_space(int32_t pid, struct address_space** space, bool modify) {
    if (pid < 0) return -3;
    uint32_t tid = pid ? task_internal_pid((uint32_t)pid) : task_tid();
    struct task_info info; if (!tid || !task_info(tid, false, &info)) return -3;
    if (pid && info.pid != task_pid()) {
        if (!task_attach_allowed(tid)) return -1;
        if (modify && !capable(23) && info.uid[0] != credentials_id(credentials_current(), false, 1)) return -1;   /* CAP_SYS_NICE */
    }
    *space = info.space; return 0;
}
static int64_t migrate_pages_call(int32_t pid, uint64_t maxnode, uint64_t old_nodes, uint64_t new_nodes) {
    bool only0; int e = nodes_check(old_nodes, maxnode, &only0); if (e) return e;
    e = nodes_check(new_nodes, maxnode, &only0); if (e) return e;
    if (!only0) return -22;   /* new nodes must be online (node 0) */
    struct address_space* space; e = target_space(pid, &space, true); if (e) return e;
    return 0;   /* every page is on node 0: none left unmoved */
}
static int64_t move_pages_call(int32_t pid, uint64_t count, uint64_t pages, uint64_t nodes, uint64_t status, uint32_t flags) {
    if (flags & ~6U) return -22;   /* MPOL_MF_MOVE | MPOL_MF_MOVE_ALL */
    if ((flags & 4) && !capable(23)) return -1;
    struct address_space* space; int e = target_space(pid, &space, true); if (e) return e;
    if (count > 0x7FFFFFFF / 8) return -22;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t page; if (copy_from_user(&page, (const void*)(pages + i * 8), 8)) return -14;
        if (nodes) { int32_t node; if (copy_from_user(&node, (const void*)(nodes + i * 4), 4)) return -14; if (node != 0) return -19; }
        uint8_t probe; int32_t state = space_access(space, page & ~4095ULL, &probe, 1, false) == 1 ? 0 : -14;
        if (status && uput32(status + i * 4, (uint32_t)state)) return -14;
    }
    return 0;
}
/* ---- robust futex lists (set_robust_list / get_robust_list, exit-time recovery) ---- */
struct robust { struct robust* next; uint32_t tid; uint64_t head; };
static struct robust* robust_lists[64];
static struct robust** robust_slot(uint32_t tid) {
    struct robust** link = &robust_lists[tid % 64];
    while (*link && (*link)->tid != tid) link = &(*link)->next;
    return link;
}
static int64_t set_robust_call(uint64_t head, uint64_t length) {
    if (length != 24) return -22;
    struct robust** link = robust_slot(task_tid());
    if (!*link) { if (!head) return 0; struct robust* r = kalloc(sizeof(*r)); if (!r) return -12; r->tid = task_tid(); *link = r; }
    (*link)->head = head; return 0;
}
static int64_t get_robust_call(int32_t pid, uint64_t head_address, uint64_t length_address) {
    uint32_t tid = pid ? task_internal_pid((uint32_t)pid) : task_tid();
    if (pid < 0 || !tid) return -3;
    if (pid && tid != task_tid() && !task_attach_allowed(tid)) return -1;
    struct task_info info; if (!task_info(tid, true, &info)) return -3;
    struct robust* r = *robust_slot(tid);
    if (uput64(head_address, r ? r->head : 0) || uput64(length_address, 24)) return -14;
    return 0;
}
static void futex_died(uint64_t address, uint32_t tid) {
    uint32_t word;
    if ((address & 3) || copy_from_user(&word, (const void*)address, 4) || (word & 0x3FFFFFFFU) != tid) return;
    uint32_t next = (word & 0x80000000U) | 0x40000000U;   /* FUTEX_WAITERS kept, FUTEX_OWNER_DIED, owner cleared */
    if (uput32(address, next)) return;
    if (word & 0x80000000U) { sys(202, address, 1 | 128, 1, 0, 0, 0); sys(202, address, 1, 1, 0, 0, 0); }   /* private + shared waiters */
}
/* Linux exit_robust_list: every lock the dying thread holds is marked FUTEX_OWNER_DIED and one waiter woken. */
static void robust_exit(uint32_t tid, uint64_t head) {
    uint64_t values[3]; if (copy_from_user(values, (const void*)head, 24)) return;
    uint32_t visible = task_visible_pid(tid); int64_t offset = (int64_t)values[1];
    uint64_t entry = values[0], pending = values[2];
    for (unsigned limit = 0; entry != head && limit < 2048; limit++) {
        uint64_t next; if (copy_from_user(&next, (const void*)(entry & ~1ULL), 8)) break;
        if (entry != pending) futex_died((entry & ~1ULL) + (uint64_t)offset, visible);
        entry = next;
    }
    if (pending) futex_died((pending & ~1ULL) + (uint64_t)offset, visible);
}
/* ---- membarrier(2) ---- */
#define MB_GLOBAL 1
#define MB_GLOBAL_EXPEDITED 2
#define MB_REGISTER_GLOBAL_EXPEDITED 4
#define MB_PRIVATE_EXPEDITED 8
#define MB_REGISTER_PRIVATE_EXPEDITED 16
#define MB_PRIVATE_EXPEDITED_SYNC_CORE 32
#define MB_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE 64
#define MB_PRIVATE_EXPEDITED_RSEQ 128
#define MB_REGISTER_PRIVATE_EXPEDITED_RSEQ 256
#define MB_GET_REGISTRATIONS 512
static struct { struct address_space* space; uint32_t flags; } mb_registered[256];
static uint32_t* mb_flags(bool create) {
    struct address_space* space = space_current();
    for (unsigned i = 0; i < 256; i++) if (mb_registered[i].space == space) return &mb_registered[i].flags;
    if (!create) return NULL;
    for (unsigned i = 0; i < 256; i++) if (!mb_registered[i].space) { mb_registered[i].space = space; mb_registered[i].flags = 0; return &mb_registered[i].flags; }
    return NULL;
}
static int64_t membarrier_call(int32_t command, uint32_t flags, int32_t cpu) {
    (void)cpu;
    if (command == MB_PRIVATE_EXPEDITED_RSEQ ? (flags & ~1U) : flags) return -22;
    uint32_t* reg = mb_flags(false); uint32_t have = reg ? *reg : 0;
    switch (command) {
    case 0: return MB_GLOBAL | MB_GLOBAL_EXPEDITED | MB_REGISTER_GLOBAL_EXPEDITED | MB_PRIVATE_EXPEDITED | MB_REGISTER_PRIVATE_EXPEDITED |
                   MB_PRIVATE_EXPEDITED_SYNC_CORE | MB_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE | MB_PRIVATE_EXPEDITED_RSEQ |
                   MB_REGISTER_PRIVATE_EXPEDITED_RSEQ | MB_GET_REGISTRATIONS;   /* MEMBARRIER_CMD_QUERY */
    case MB_GLOBAL: case MB_GLOBAL_EXPEDITED:
        __atomic_thread_fence(__ATOMIC_SEQ_CST); smp_tlb_shootdown(0, false); return 0;   /* every CPU takes a serializing IPI */
    case MB_REGISTER_GLOBAL_EXPEDITED: case MB_REGISTER_PRIVATE_EXPEDITED: case MB_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
    case MB_REGISTER_PRIVATE_EXPEDITED_RSEQ:
        reg = mb_flags(true); if (!reg) return -12;
        *reg |= (uint32_t)command; return 0;
    case MB_PRIVATE_EXPEDITED: case MB_PRIVATE_EXPEDITED_SYNC_CORE: case MB_PRIVATE_EXPEDITED_RSEQ:
        if (!(have & ((uint32_t)command << 1))) return -1;   /* EPERM: not registered */
        if (command == MB_PRIVATE_EXPEDITED_RSEQ) task_rseq_mark_process();   /* critical sections restart */
        __atomic_thread_fence(__ATOMIC_SEQ_CST); smp_tlb_shootdown(space_root(space_current()), false); return 0;
    case MB_GET_REGISTRATIONS: return have;
    }
    return -22;
}
/* ---- process_vm_readv / process_vm_writev ---- */
static int64_t process_vm_call(int32_t pid, uint64_t local, uint64_t local_count, uint64_t remote, uint64_t remote_count, uint64_t flags, bool write) {
    if (flags) return -22;
    if (local_count > 1024 || remote_count > 1024) return -22;
    if ((local_count && !accessible(local, local_count * 16, false)) || (remote_count && !accessible(remote, remote_count * 16, false))) return -14;
    for (uint64_t i = 0; i < local_count + remote_count; i++) {   /* abi3b: Linux import_iovec - a negative length is EINVAL before anything moves */
        uint64_t length; if (copy_from_user(&length, (const void*)((i < local_count ? local + i * 16 : remote + (i - local_count) * 16) + 8), 8)) return -14;
        if ((int64_t)length < 0) return -22;
    }
    uint32_t tid = pid > 0 ? task_internal_pid((uint32_t)pid) : 0;
    struct task_info info; if (!tid || !task_info(tid, false, &info)) return -3;
    if (!task_attach_allowed(tid)) return -1;
    uint8_t* bounce = (void*)page_alloc(); if (!bounce) return -12;
    uint64_t li = 0, loff = 0, done = 0; int64_t result = 0;
    for (uint64_t ri = 0; ri < remote_count && result == 0; ri++) {
        uint64_t rv[2]; copy_from_user(rv, (const void*)(remote + ri * 16), 16);
        for (uint64_t roff = 0; roff < rv[1];) {
            while (li < local_count) { uint64_t lv[2]; copy_from_user(lv, (const void*)(local + li * 16), 16); if (loff < lv[1]) break; li++; loff = 0; }
            if (li >= local_count) { ri = remote_count; break; }
            uint64_t lv[2]; copy_from_user(lv, (const void*)(local + li * 16), 16);
            uint64_t n = rv[1] - roff; if (n > lv[1] - loff) n = lv[1] - loff; if (n > 4096) n = 4096;
            int64_t moved;
            if (write) {
                if (copy_from_user(bounce, (const void*)(lv[0] + loff), n)) { result = -14; break; }
                moved = space_access(info.space, rv[0] + roff, bounce, n, true);
            } else {
                moved = space_access(info.space, rv[0] + roff, bounce, n, false);
                if (moved > 0 && copy_to_user((void*)(lv[0] + loff), bounce, (uint64_t)moved)) { result = -14; break; }
            }
            if (moved <= 0) { result = -14; break; }
            done += (uint64_t)moved; roff += (uint64_t)moved; loff += (uint64_t)moved;
            if ((uint64_t)moved < n) { result = -14; break; }
        }
    }
    page_free((uint64_t)bounce);
    return done ? (int64_t)done : result;
}
/* ---- kcmp(2) ---- */
struct signal_state* task_signal_target(uint32_t pid, uint32_t tid);
void* signals_handlers_id(struct signal_state* state);   /* signal.c */
bool event_poll_watch(struct event_poll* poll, unsigned index, int* fd, uint32_t* events, uint64_t* data, struct open_file** description);   /* event.c */
static uint64_t kcmp_key;
static int64_t order(const void* a, const void* b) {
    if (!kcmp_key) native_random(&kcmp_key, sizeof(kcmp_key));
    uint64_t x = (uint64_t)(uintptr_t)a ^ kcmp_key, y = (uint64_t)(uintptr_t)b ^ kcmp_key;
    return x == y ? 0 : x < y ? 1 : 2;
}
static int64_t kcmp_call(int32_t pid1, int32_t pid2, int32_t type, uint64_t idx1, uint64_t idx2) {
    uint32_t t1 = pid1 > 0 ? task_internal_pid((uint32_t)pid1) : 0, t2 = pid2 > 0 ? task_internal_pid((uint32_t)pid2) : 0;
    struct task_info a, b;
    if (!t1 || !t2 || !task_info(t1, true, &a) || !task_info(t2, true, &b)) return -3;
    if (!task_attach_allowed(t1) || !task_attach_allowed(t2)) return -1;
    switch (type) {
    case 0: {   /* KCMP_FILE */
        struct open_file* f1 = fd_lookup_table(task_files(t1), (uint32_t)idx1), *f2 = fd_lookup_table(task_files(t2), (uint32_t)idx2);
        if (!f1 || !f2) return -9;
        return order(f1, f2);
    }
    case 1: return order(a.space, b.space);
    case 2: return order(task_files(t1), task_files(t2));
    case 3: return order(task_filesystem(t1), task_filesystem(t2));
    case 4: return order(signals_handlers_id(task_signal_target(a.pid, t1)), signals_handlers_id(task_signal_target(b.pid, t2)));
    case 5: return 0;   /* KCMP_IO: no task has an I/O context */
    case 6:   /* KCMP_SYSVSEM: undo lists are per process; none (NULL in Linux) compares equal to none (LTP kcmp03) */
        if (!sysvipc_has_undo(a.pid) && !sysvipc_has_undo(b.pid)) return 0;
        return order((void*)(uintptr_t)a.pid, (void*)(uintptr_t)b.pid);
    case 7: {   /* KCMP_EPOLL_TFD: struct kcmp_epoll_slot {efd, tfd, toff} */
        uint32_t slot[3]; if (!accessible(idx2, 12, false) || copy_from_user(slot, (const void*)idx2, 12)) return -14;
        struct open_file* f1 = fd_lookup_table(task_files(t1), (uint32_t)idx1); if (!f1) return -9;
        struct open_file* ep = fd_lookup_table(task_files(t2), slot[0]); if (!ep) return -9;
        struct event_poll* poll = fd_epoll(ep); if (!poll) return -22;
        unsigned seen = 0; int fd; uint32_t events; uint64_t data; struct open_file* watched;
        for (unsigned i = 0; event_poll_watch(poll, i, &fd, &events, &data, &watched); i++) {
            if (fd != (int)slot[1]) continue;
            if (seen++ == slot[2]) return order(f1, watched);
        }
        return -2;
    }
    }
    return -22;
}
/* ---- sched_setattr / sched_getattr ---- */
static int64_t sched_getattr_call(int32_t pid, uint64_t address, uint32_t size, uint32_t flags) {
    if (!address || flags || pid < 0 || size < 48 || size > 4096) return -22;   /* kabi3: NULL too (Linux sched_getattr) */
    if (!accessible(address, size, true)) return -14;
    int64_t policy = sys(145, (uint64_t)(int64_t)pid, 0, 0, 0, 0, 0); if (policy < 0) return policy;
    struct { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t priority; uint64_t runtime, deadline, period; uint32_t util_min, util_max; } a;
    memset(&a, 0, sizeof(a));
    a.size = size < sizeof(a) ? size : sizeof(a); a.policy = (uint32_t)policy & ~0x40000000U; a.flags = policy & 0x40000000 ? 1 : 0;
    int64_t prio = sys(140, 0, (uint64_t)(int64_t)pid, 0, 0, 0, 0);   /* getpriority: 20 - nice */
    a.nice = prio >= 0 ? (int32_t)(20 - prio) : 0; a.util_max = 1024;
    if (a.policy == 6) {   /* abi3b: the deadline parameters (LTP sched_getattr01) */
        int64_t task_sched_deadline(int32_t pid, bool set, uint64_t v[3], bool reset_on_fork);
        uint64_t v[3]; if (!task_sched_deadline(pid, false, v, false)) { a.runtime = v[0]; a.deadline = v[1]; a.period = v[2]; }
        a.nice = 0;
    }
    if (clear_user(address, size)) return -14;
    if (copy_to_user((void*)address, &a, a.size)) return -14;
    int64_t e = sys(143, (uint64_t)(int64_t)pid, address + 20, 0, 0, 0, 0);   /* sched_getparam into sched_priority */
    return e < 0 ? e : 0;
}
static int64_t sched_setattr_call(int32_t pid, uint64_t address, uint32_t flags) {
    if (!address || flags || pid < 0) return -22;
    uint32_t size; if (!accessible(address, 4, true) || copy_from_user(&size, (const void*)address, 4)) return -14;
    if (!size) size = 48;
    if (size < 48 || size > 4096) { uput32(address, 56); return -7; }
    if (!accessible(address, size, false)) return -14;
    for (uint64_t at = 56; at < size; at++) { uint8_t b; copy_from_user(&b, (const void*)(address + at), 1); if (b) { uput32(address, 56); return -7; } }
    struct { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t priority; uint64_t runtime, deadline, period; } a;
    copy_from_user(&a, (const void*)address, sizeof(a));
    if (a.flags & ~0x7FULL) return -22;
    if (a.flags & 0x60) return -95;                  /* SCHED_FLAG_UTIL_CLAMP_*: no utilization clamping */
    if (pid && sys(145, (uint64_t)(int64_t)pid, 0, 0, 0, 0, 0) == -3) return -3;   /* kabi3: no such process before admission (LTP sched_setattr02) */
    if (a.policy == 6) {   /* kabi3: Linux __checkparam_dl first (EINVAL), then no bandwidth to admit (LTP sched_setattr02) */
        uint64_t period = a.period ? a.period : a.deadline;
        if (!a.deadline || a.runtime < 1024 || ((a.deadline | a.period) >> 63) || period < a.deadline || a.deadline < a.runtime ||
            period < 100000ULL || period > 4194304000ULL) return -22;
    }
    if (a.policy == 6) {   /* abi3b: SCHED_DEADLINE - admission control and the parameters (process.c task_sched_deadline; LTP sched_setattr01) */
        int64_t task_sched_deadline(int32_t pid, bool set, uint64_t v[3], bool reset_on_fork);
        uint64_t v[3] = {a.runtime, a.deadline, a.period ? a.period : a.deadline};
        return task_sched_deadline(pid, true, v, (a.flags & 1) != 0);
    }
    if (a.flags & 2) return -16;   /* SCHED_FLAG_RECLAIM without SCHED_DEADLINE */
    if (a.policy > 5 || a.policy == 4) return -22;
    if (a.nice < -20 || a.nice > 19) { if (a.policy == 0 || a.policy == 3) return -22; }
    if (!(a.flags & 8)) {   /* !SCHED_FLAG_KEEP_POLICY */
        uint64_t policy = a.policy | (a.flags & 1 ? 0x40000000U : 0);
        int64_t e = sys(144, (uint64_t)(int64_t)pid, policy, address + 20, 0, 0, 0); if (e < 0) return e;
    } else if (!(a.flags & 0x10)) {
        int64_t e = sys(142, (uint64_t)(int64_t)pid, address + 20, 0, 0, 0, 0); if (e < 0) return e;
    }
    if (a.policy == 0 || a.policy == 3) { int64_t e = sys(141, 0, (uint64_t)(int64_t)pid, (uint64_t)(int64_t)a.nice, 0, 0, 0); if (e < 0) return e; }
    return 0;
}
/* ---- process_madvise / process_mrelease / set_mempolicy_home_node ---- */
int pidfd_process(struct open_file* description, uint32_t* pid);   /* pidfd.c */
static int64_t process_madvise_call(int32_t pidfd, uint64_t vectors, uint64_t count, int32_t advice, uint32_t flags) {
    if (flags) return -22;
    if (advice != 20 && advice != 21 && advice != 3 && advice != 25) return -22;   /* MADV_COLD, PAGEOUT, WILLNEED, COLLAPSE */
    if (count > 1024) return -22;
    struct open_file* f = fd_lookup((uint64_t)(int64_t)pidfd); if (!f) return -9;
    uint32_t pid; int e = pidfd_process(f, &pid); if (e) return e;
    uint32_t tid = task_live_thread(pid); if (!tid) return -3;
    if (pid != task_pid() && (!task_attach_allowed(tid) || !capable(23))) return -1;
    if (count && !accessible(vectors, count * 16, false)) return -14;
    uint64_t total = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t v[2]; copy_from_user(v, (const void*)(vectors + i * 16), 16);
        if (v[0] & 4095) return total ? (int64_t)total : -22;
        if (pid == task_pid() && v[1]) { int64_t r = sys(28, v[0], v[1], (uint64_t)(int64_t)advice, 0, 0, 0); if (r < 0 && r != -22) return total ? (int64_t)total : r; }
        total += v[1];   /* reclaim hints for another process: honoured lazily by reclaim (no forced paging) */
    }
    return (int64_t)total;
}
static int64_t process_mrelease_call(int32_t pidfd, uint32_t flags) {
    if (flags) return -22;
    struct open_file* f = fd_lookup((uint64_t)(int64_t)pidfd); if (!f) return -9;
    uint32_t pid; int e = pidfd_process(f, &pid); if (e) return e;
    int state = task_pidfd_state(pid);
    if (state == 0) return -22;   /* not exiting: Linux EINVAL */
    return 0;                     /* its memory goes with its exit */
}
static int64_t home_node_call(uint64_t start, uint64_t length, uint64_t node, uint64_t flags) {
    if (start & 4095) return -22;
    if (flags) return -22;
    if (node != 0) return node >= 1024 ? -22 : -22;
    if (start + ((length + 4095) & ~4095ULL) < start) return -22;
    return 0;   /* no area here carries an MPOL_BIND / MPOL_PREFERRED_MANY policy (mbind keeps none per area) */
}
/* ---- futex2: futex_wake (454), futex_wait (455), futex_requeue (456) ---- */
#define FUTEX2_SIZE_U32 2U
#define FUTEX2_PRIVATE 128U
static int futex2_flags(uint32_t flags) {
    if (flags & ~(3U | 128U | 4U)) return -22;
    if ((flags & 3) != FUTEX2_SIZE_U32) return -22;   /* 8/16/64-bit futexes: not supported (Linux: EINVAL too) */
    if (flags & 4) return -22;                         /* FUTEX2_NUMA */
    return 0;
}
static int64_t futex_wake2(uint64_t address, uint64_t mask, int32_t count, uint32_t flags) {
    int e = futex2_flags(flags); if (e) return e;
    if (!mask || (mask >> 32)) return -22;
    if (count <= 0) return count < 0 ? -22 : 0;
    return sys(202, address, 10 | (flags & FUTEX2_PRIVATE ? 128 : 0), (uint64_t)count, 0, 0, mask);
}
static int64_t futex_wait2(uint64_t address, uint64_t value, uint64_t mask, uint32_t flags, uint64_t timeout, int32_t clock) {
    int e = futex2_flags(flags); if (e) return e;
    if (!mask || (mask >> 32) || (value >> 32)) return -22;
    if (timeout && clock != 1 && clock != 0) return -22;   /* CLOCK_MONOTONIC or CLOCK_REALTIME */
    uint64_t op = 9 | (flags & FUTEX2_PRIVATE ? 128 : 0) | (timeout && clock == 0 ? 256 : 0);   /* WAIT_BITSET, CLOCK_REALTIME */
    return sys(202, address, op, value, timeout, 0, mask);
}
static int64_t futex_requeue2(uint64_t waiters, uint32_t flags, int32_t wake, int32_t requeue) {
    if (flags) return -22;
    uint64_t w[6];   /* struct futex_waitv[2]: {u64 val; u64 uaddr; u32 flags; u32 reserved} */
    if (!accessible(waiters, 48, false) || copy_from_user(w, (const void*)waiters, 48)) return -14;
    uint32_t f0 = (uint32_t)w[2], f1 = (uint32_t)w[5];
    if ((w[2] >> 32) || (w[5] >> 32)) return -22;
    int e = futex2_flags(f0); if (e) return e;
    e = futex2_flags(f1); if (e) return e;
    if ((f0 & FUTEX2_PRIVATE) != (f1 & FUTEX2_PRIVATE) || (w[0] >> 32)) return -22;
    if (wake < 0 || requeue < 0) return -22;
    return sys(202, w[1], 4 | (f0 & FUTEX2_PRIVATE ? 128 : 0), (uint64_t)wake, (uint64_t)requeue, w[4], w[0]);   /* FUTEX_CMP_REQUEUE */
}
/* ---- LSM syscalls: lsm_list_modules, lsm_get_self_attr, lsm_set_self_attr ---- */
static int64_t lsm_list(uint64_t ids, uint64_t size_address, uint32_t flags) {
    if (flags) return -22;
    static const uint64_t list[] = {100, 107, 108, 110};   /* LSM_ID_CAPABILITY, YAMA, LOCKDOWN, LANDLOCK */
    uint32_t size; if (copy_from_user(&size, (const void*)size_address, 4)) return -14;
    uint32_t need = sizeof(list);
    if (uput32(size_address, need)) return -14;
    if (size < need) return -7;
    if (copy_to_user((void*)ids, list, need)) return -14;
    return 4;
}
static int64_t lsm_get(uint32_t attr, uint64_t context, uint64_t size_address, uint32_t flags) {
    if (flags & ~1U) return -22;   /* LSM_FLAG_SINGLE */
    if (attr < 100 || attr > 105) return -95;   /* LSM_ATTR_CURRENT .. SOCKCREATE */
    uint32_t size; if (copy_from_user(&size, (const void*)size_address, 4)) return -14;
    (void)context;
    if (uput32(size_address, 0)) return -14;
    return flags & 1 ? -95 : 0;   /* no loaded LSM keeps process attributes (no SELinux/AppArmor/Smack) */
}
/* ---- open_by_handle_at: handles name_to_handle_at gave out (fsext.c: {inode, device}) back to their path ---- */
#define HANDLES 32
static struct { uint64_t inode, dev; char path[FAT32_PATH_MAX]; } handles[HANDLES]; static unsigned handle_next;   /* (static: the boot self-tests' page baselines) */
void kabi3_handle_note(uint64_t inode, uint64_t dev, const char* path) {
    for (unsigned i = 0; i < HANDLES; i++) if (handles[i].inode == inode && handles[i].dev == dev && !strcmp(handles[i].path, path)) return;
    if (strlen(path) >= FAT32_PATH_MAX) return;
    unsigned i = handle_next++ % HANDLES;
    handles[i].inode = inode; handles[i].dev = dev; strcpy(handles[i].path, path);
}
static int64_t open_by_handle_call(int32_t mount_fd, uint64_t address, uint32_t flags) {
    if (!capable(2)) return -1;   /* CAP_DAC_READ_SEARCH */
    if (mount_fd != -100 && !fd_lookup((uint64_t)(int64_t)mount_fd)) return -9;
    uint32_t header[2]; if (copy_from_user(header, (const void*)address, 8)) return -14;
    if (!header[0] || header[0] > 128) return -22;
    uint8_t payload[128]; if (copy_from_user(payload, (const void*)(address + 8), header[0])) return -14;
    if (header[0] != 12) return -116;   /* ESTALE: not one of ours */
    uint64_t inode; uint32_t dev; memcpy(&inode, payload, 8); memcpy(&dev, payload + 8, 4);
    if (mount_fd != -100) {   /* abi3b: decoded on mount_fd's filesystem - a handle of another one is stale (Linux exportfs; LTP open_by_handle_at02) */
        struct linux_stat on; struct open_file* m = fd_lookup((uint64_t)(int64_t)mount_fd);
        if (fd_description_stat(m, &on) || (uint32_t)on.dev != dev) return -116;
    }
    for (unsigned i = 0; i < HANDLES; i++) {
        if (handles[i].inode != inode || handles[i].dev != dev || !handles[i].path[0]) continue;
        struct linux_stat st; KPATH(path); strcpy(path, handles[i].path);
        if (native_path_stat(path, NULL, false, &st) || st.ino != inode || st.dev != dev) continue;   /* gone or replaced */
        return kernel_open_path(path, flags | 0x20000, 0);   /* the object itself, never a symlink's target */
    }
    return -116;
}
int64_t segments_thread_area(bool set, uint64_t address);   /* segments.c */
int64_t kabi3x_call(struct registers* r) {
    switch (r->rax) {
    case 78: return getdents_call((uint32_t)r->rdi, r->rsi, (uint32_t)r->rdx);
    case 136: return ustat_call((uint32_t)r->rdi, r->rsi);
    case 139: return sysfs_call((int32_t)r->rdi, r->rsi, r->rdx);
    case 148: return rr_interval_call((int32_t)r->rdi, r->rsi);
    case 153:
        if (!capable(26)) return -1;   /* CAP_SYS_TTY_CONFIG */
        if (task_terminal()) terminal_session_exit(task_terminal());
        return 0;
    case 175: return init_module_call(r->rdi, r->rsi, r->rdx);
    case 176: return delete_module_call(r->rdi, (uint32_t)r->rsi);
    case 313: return finit_module_call((int32_t)r->rdi, r->rsi, (uint32_t)r->rdx);
    case 219: return -4;   /* restart_syscall: nothing to restart */
    case 256: return migrate_pages_call((int32_t)r->rdi, r->rsi, r->rdx, r->r10);
    case 279: return move_pages_call((int32_t)r->rdi, r->rsi, r->rdx, r->r10, r->r8, (uint32_t)r->r9);
    case 273: return set_robust_call(r->rdi, r->rsi);
    case 274: return get_robust_call((int32_t)r->rdi, r->rsi, r->rdx);
    case 298: {   /* perf_event_open: no PMU, no software events */
        uint32_t size; if (!accessible(r->rdi, 8, false) || copy_from_user(&size, (const void*)(r->rdi + 4), 4)) return -14;
        if (size > 4096) return -7;
        if (r->r8 & ~0xFULL) return -22;
        if (!capable(38) && !capable(21)) return -13;   /* CAP_PERFMON: perf_event_paranoid 3 (Debian) */
        return -2;
    }
    case 310: case 311: return process_vm_call((int32_t)r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9, r->rax == 311);
    case 312: return kcmp_call((int32_t)r->rdi, (int32_t)r->rsi, (int32_t)r->rdx, r->r10, r->r8);
    case 314: return sched_setattr_call((int32_t)r->rdi, r->rsi, (uint32_t)r->rdx);
    case 315: return sched_getattr_call((int32_t)r->rdi, r->rsi, (uint32_t)r->rdx, (uint32_t)r->r10);
    case 324: return membarrier_call((int32_t)r->rdi, (uint32_t)r->rsi, (int32_t)r->rdx);
    case 440: return process_madvise_call((int32_t)r->rdi, r->rsi, r->rdx, (int32_t)r->r10, (uint32_t)r->r8);
    case 448: return process_mrelease_call((int32_t)r->rdi, (uint32_t)r->rsi);
    case 450: return home_node_call(r->rdi, r->rsi, r->rdx, r->r10);
    case 453: return r->rdx & ~3ULL ? -22 : -95;   /* map_shadow_stack: no user shadow stacks (CET) */
    case 454: return futex_wake2(r->rdi, r->rsi, (int32_t)r->rdx, (uint32_t)r->r10);
    case 455: return futex_wait2(r->rdi, r->rsi, r->rdx, (uint32_t)r->r10, r->r8, (int32_t)r->r9);
    case 456: return futex_requeue2(r->rdi, (uint32_t)r->rsi, (int32_t)r->rdx, (int32_t)r->r10);
    case 459: return lsm_get((uint32_t)r->rdi, r->rsi, r->rdx, (uint32_t)r->r10);
    case 460: return (r->r10) ? -22 : -95;   /* lsm_set_self_attr: no attributes to set */
    case 461: return lsm_list(r->rdi, r->rsi, (uint32_t)r->rdx);
    case 205: case 211: return segments_thread_area(r->rax == 205, r->rdi);   /* set/get_thread_area from 64-bit code too (Linux) */
    case 304: return (r->rdx & 0x40) ? -22 : open_by_handle_call((int32_t)r->rdi, r->rsi, (uint32_t)r->rdx);
    }
    return -38;
}
/* process.c: a thread exits (exec: the whole old image) - robust futexes, membarrier registrations */
/* prctl options beyond credentials.c's (kabi3 surface audit). Unknown options answer EINVAL, as Linux. */
int64_t task_prctl_state(unsigned what, uint64_t value);   /* process.c */
static struct { uint32_t tid; uint64_t slack, standard; } slacks[64];   /* kabi3: standard = the thread's default slack (Linux default_timer_slack_ns) */
static int slack_slot(uint32_t tid, bool create) {
    for (unsigned i = 0; i < 64; i++) if (slacks[i].tid == tid) return (int)i;
    if (create) for (unsigned i = 0; i < 64; i++) if (!slacks[i].tid) { slacks[i].tid = tid; slacks[i].slack = slacks[i].standard = 50000; return (int)i; }
    return -1;
}
/* process.c task_clone: the child's slack and default slack are the parent's current slack (Linux copy_process; LTP prctl08) */
void kabi3_task_clone(uint32_t parent, uint32_t child) {
    int from = slack_slot(parent, false); if (from < 0 || slacks[from].slack == 50000) return;
    uint64_t slack = slacks[from].slack; int to = slack_slot(child, true); if (to < 0) return;
    slacks[to].slack = slacks[to].standard = slack;
}
int64_t kabi3_prctl(struct registers* r) {
    uint64_t option = r->rdi, a2 = r->rsi, a3 = r->rdx, a4 = r->r10, a5 = r->r8;
    switch (option) {
    case 13: return 0;                                                     /* PR_GET_TIMING: PR_TIMING_STATISTICAL */
    case 14: return a2 ? -22 : 0;                                          /* PR_SET_TIMING: only statistical */
    case 25: { int task_tsc_mode(int set); uint32_t mode = (uint32_t)task_tsc_mode(-1); return copy_to_user((void*)a2, &mode, 4) ? -14 : 0; }   /* PR_GET_TSC */
    case 26: { int task_tsc_mode(int set); if (a2 != 1 && a2 != 2) return -22; task_tsc_mode((int)a2); return 0; }   /* abi3b: PR_SET_TSC - PR_TSC_SIGSEGV sets CR4.TSD while the task runs (process.c) */
    case 29: {                                                             /* PR_SET_TIMERSLACK (per thread; 0: back to the thread's default) */
        int slot = slack_slot(task_tid(), a2 != 0);
        if (slot < 0) return a2 ? -12 : 0;
        slacks[slot].slack = a2 ? a2 : slacks[slot].standard;
        if (slacks[slot].slack == 50000 && slacks[slot].standard == 50000) slacks[slot].tid = 0;
        return 0;
    }
    case 30: { int slot = slack_slot(task_tid(), false); return slot < 0 ? 50000 : (int64_t)slacks[slot].slack; }   /* PR_GET_TIMERSLACK */
    case 31: case 32: return 0;                                            /* PR_TASK_PERF_EVENTS_DISABLE/ENABLE */
    case 33:                                                               /* PR_MCE_KILL */
        if (a4 || a5) return -22;
        if (a2 == 0) return a3 ? -22 : 0;                                  /* PR_MCE_KILL_CLEAR */
        return a2 == 1 && a3 <= 2 ? 0 : -22;                               /* PR_MCE_KILL_SET: EARLY/LATE/DEFAULT */
    case 34: return a2 || a3 || a4 || a5 ? -22 : 2;                        /* PR_MCE_KILL_GET: PR_MCE_KILL_DEFAULT */
    case 35: return capable(24) ? -22 : -1;                                /* PR_SET_MM: CAP_SYS_RESOURCE, then no fields */
    case 36: return task_prctl_state(0, a2);                               /* PR_SET_CHILD_SUBREAPER */
    case 37: { int32_t v = (int32_t)task_prctl_state(1, 0); return copy_to_user((void*)a2, &v, 4) ? -14 : 0; }
    case 40: { uint64_t v = (uint64_t)task_prctl_state(2, 0); return copy_to_user((void*)a2, &v, 8) ? -14 : 0; }   /* PR_GET_TID_ADDRESS */
    case 41: case 42: case 57: case 58: case 67: case 68: {
        if (a3 || a4 || a5 || (option == 42 && a2) || (option == 58 && a2) || (option == 68 && a2)) return -22;
        uint8_t flags = (uint8_t)task_prctl_state(3, 0), bit = option <= 42 ? 1 : option <= 58 ? 2 : 16;
        if (option == 42 || option == 58 || option == 68) return (flags & bit) != 0;
        if ((option == 57 || option == 67) && !capable(24)) return -1;    /* IO_FLUSHER / MEMORY_MERGE: CAP_SYS_RESOURCE */
        if (a2 > 1) return -22;
        return task_prctl_state(4, a2 ? (flags | bit) : (flags & ~bit));
    }
    case 52: return a2 <= 2 && !a3 && !a4 && !a5 ? 0 : -22;              /* PR_GET_SPECULATION_CTRL: PR_SPEC_NOT_AFFECTED */
    case 53: return a2 <= 2 ? -6 : -22;                                    /* PR_SET_SPECULATION_CTRL: ENXIO (not affected) */
    case 65: {                                                             /* PR_SET_MDWE (memory-deny-write-execute: kept, not enforced) */
        if (a3 || a4 || a5 || (a2 & ~3ULL) || (a2 == 2)) return -22;
        uint8_t flags = (uint8_t)task_prctl_state(3, 0), now = (uint8_t)((a2 & 1 ? 4 : 0) | (a2 & 2 ? 8 : 0));
        if ((flags & 4) && (flags & 12) != now) return -1;                 /* once set it cannot be changed */
        return task_prctl_state(4, (flags & ~12) | now);
    }
    case 66: return a2 || a3 || a4 || a5 ? -22 : ((uint8_t)task_prctl_state(3, 0) & 4 ? 1 : 0) | ((uint8_t)task_prctl_state(3, 0) & 8 ? 2 : 0);
    }
    return -22;   /* (PR_GET/SET_ENDIAN, FPEMU, FPEXC, UNALIGN, TAGGED_ADDR, SME/SVE, RISC-V... do not exist on x86-64) */
}
void kabi3_task_exit(uint32_t tid, bool last_user) {
    for (unsigned i = 0; i < 64; i++) if (slacks[i].tid == tid) slacks[i].tid = 0;
    struct robust** link = robust_slot(tid);
    if (*link) { struct robust* r = *link; *link = r->next; if (r->head) robust_exit(tid, r->head); kfree(r, sizeof(*r)); }
    if (last_user) { uint32_t* reg = mb_flags(false); if (reg) for (unsigned i = 0; i < 256; i++) if (&mb_registered[i].flags == reg) mb_registered[i].space = NULL; }
}
