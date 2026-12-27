/* Native procfs exposes live task metadata and actual credential namespace maps. */
#include "native.h"
#include "../../kernel/string.h"
#include "gpu.h"
#include "swap.h"
#include "cgroup.h"
/* Namespaces of cont3 (cgroup, mount, UTS): /proc/PID/ns/{cgroup,mnt,uts} as nsfs links, opened files retain the
 * namespace and work with setns(2). One class per kind: the task's namespace, references, inode, setns. */
struct cgroup_ns* task_cgroup_ns(uint32_t tid);   /* process.c */
struct mnt_namespace; struct uts_ns;
struct mnt_namespace* task_mnt_ns(uint32_t tid); struct mnt_namespace* mntns_get(struct mnt_namespace* ns); void mntns_put(struct mnt_namespace* ns);
uint64_t mntns_inode(struct mnt_namespace* ns); int mntns_setns(struct mnt_namespace* ns); struct user_namespace* mntns_owner(struct mnt_namespace* ns);   /* mount.c */
struct uts_ns* task_uts_ns(uint32_t tid); struct uts_ns* uts_ns_get(struct uts_ns* ns); void uts_ns_put(struct uts_ns* ns);
uint64_t uts_ns_inode(struct uts_ns* ns); int uts_ns_setns(struct uts_ns* ns); struct user_namespace* uts_ns_owner(struct uts_ns* ns);   /* uts.c */
static struct user_namespace* ns0_owner(void* n) { return cgroup_ns_owner(n); } static struct user_namespace* ns1_owner(void* n) { return mntns_owner(n); }
static struct user_namespace* ns2_owner(void* n) { return uts_ns_owner(n); }
static void* ns0_task(uint32_t t) { return task_cgroup_ns(t); } static void* ns0_get(void* n) { return cgroup_ns_get(n); }
static void ns0_put(void* n) { cgroup_ns_put(n); } static uint64_t ns0_inode(void* n) { return cgroup_ns_inode(n); } static int ns0_setns(void* n) { return cgroup_ns_setns(n); }
static void* ns1_task(uint32_t t) { return task_mnt_ns(t); } static void* ns1_get(void* n) { return mntns_get(n); }
static void ns1_put(void* n) { mntns_put(n); } static uint64_t ns1_inode(void* n) { return mntns_inode(n); } static int ns1_setns(void* n) { return mntns_setns(n); }
static void* ns2_task(uint32_t t) { return task_uts_ns(t); } static void* ns2_get(void* n) { return uts_ns_get(n); }
static void ns2_put(void* n) { uts_ns_put(n); } static uint64_t ns2_inode(void* n) { return uts_ns_inode(n); } static int ns2_setns(void* n) { return uts_ns_setns(n); }
static const struct ns_class { const char* name; uint64_t flag; void* (*task)(uint32_t); void* (*get)(void*); void (*put)(void*); uint64_t (*inode)(void*); int (*setns)(void*); struct user_namespace* (*owner)(void*); } ns_classes[3] = {
    {"cgroup", 0x02000000UL, ns0_task, ns0_get, ns0_put, ns0_inode, ns0_setns, ns0_owner},
    {"mnt", 0x00020000UL, ns1_task, ns1_get, ns1_put, ns1_inode, ns1_setns, ns1_owner},
    {"uts", 0x04000000UL, ns2_task, ns2_get, ns2_put, ns2_inode, ns2_setns, ns2_owner},
};

enum kind { ROOT, PROCESS, TASKS, THREAD, FDS, FD_LINK, UID_MAP, GID_MAP, SETGROUPS, NS_DIR, NS_USER, SELF, THREAD_SELF, EXE, NS_PID, NS_CHILDREN, FDINFO_DIR, FDINFO, CWD_LINK, ROOT_LINK, CPUINFO, MEMINFO, SYSFS, EXT_FILE, EXT_DIR, EXT_TASK, RESOLV, NS_NET, NS_IPC,
            CGROUPFS, NS_CGROUP, NS_MNT, NS_UTS };   /* cgroup.c: /sys/fs/cgroup (fd = node, tid = generation); ns_classes */
static int extra_ns(int kind) { return kind == NS_CGROUP ? 0 : kind == NS_MNT ? 1 : kind == NS_UTS ? 2 : -1; }
#define EXT_THREAD 0x80000000U /* EXT_TASK index flag: below /proc/<pid>/task/<tid> */
struct node { enum kind kind; uint32_t tid, group, fd; struct pid_namespace* view; };   /* view: the pid namespace of the proc mount (NULL: the initial one) */
struct proc_handle {
    struct node node; struct user_namespace* space; struct credentials* opener;
    struct pid_namespace* pid_space;
    int ns_kind; uint32_t ns_slot;                       /* ns/net, ns/ipc: the namespace bound at open (retained) */
    struct address_space* image; unsigned image_users;   /* /proc/PID/{mem,environ,maps}: the space bound at open (retained), I/O in flight */
    struct proc_handle* next_image;                       /* bound_images list (big kernel lock) */
    void* extra; int extra_class;                         /* ns/{cgroup,mnt,uts}: the namespace bound at open (retained) */
    bool link_itself;                                     /* abi3b: O_PATH|O_NOFOLLOW of a magic link - the link, not its target: nothing is bound */
    struct mnt_namespace* mounts; uint64_t mount_event;   /* abi3b: mounts, mountinfo - their namespace (retained), its event when opened or last read */
};
/* ---- cont3 proc pidns view BEGIN ----
 * The kernel's procfs belongs to the initial PID namespace. A proc mounted inside another PID namespace (a
 * container's /proc: mount.c records the mounter's namespace, mount_proc_view) shows that namespace, as on Linux: its
 * numbers in names, /proc/self and readdir, and only the tasks it contains. Nodes keep the kernel's (global) ids. */
struct pid_namespace* mount_proc_view(const char* path);
static uint32_t view_number(struct pid_namespace* view, uint32_t global) {   /* 0: not visible from that namespace */
    if (!view || !global) return global;
    struct pid_identity* identity = pid_lookup(global, pid_namespace_root());
    return identity ? pid_number(identity, view) : 0;
}
static uint32_t view_global(struct pid_namespace* view, uint32_t number) {   /* the global id of `number` in view, or 0 */
    if (!view) return number;
    struct pid_identity* identity = pid_lookup(number, view);
    return identity ? identity->numbers[0] : 0;
}
/* ---- cont3 proc pidns view END ---- */
/* abi3b: /proc/mounts, /proc/PID/mounts and mountinfo are pollable (Linux mounts_poll): always readable, plus
 * EPOLLPRI|EPOLLERR once the mount table changed after the open or the last read (mount.c touch_namespace). */
uint64_t mntns_event(struct mnt_namespace* ns);   /* mount.c: counts its changes; the namespace is the event source */
static bool mounts_node(struct node n) {
    return (n.kind == EXT_FILE && n.fd == 5 /* procext.c globals: "mounts" */) ||
           (n.kind == EXT_TASK && ((n.fd & ~EXT_THREAD) == 7 || (n.fd & ~EXT_THREAD) == 8) /* MOUNTS, MOUNTINFO */);
}
static struct mnt_namespace* mounts_of(struct node n) { return mounts_node(n) ? mntns_get(task_mnt_ns(n.kind == EXT_TASK ? n.tid : task_tid())) : NULL; }
bool proc_handle_pollable(struct proc_handle* handle) { return handle->mounts != NULL; }
void* proc_handle_source(struct proc_handle* handle) { return handle->mounts; }
uint32_t proc_handle_ready(struct proc_handle* handle) { return handle->mounts && mntns_event(handle->mounts) != handle->mount_event ? 5 | 2 | 8 : 5; }
/* This procfs is mounted in the initial PID namespace; self links use its IDs. */
static bool namespace_node(enum kind kind) { return kind == NS_USER || kind == NS_PID || kind == NS_CHILDREN || kind == NS_NET || kind == NS_IPC || extra_ns(kind) >= 0; }
/* ns/net and ns/ipc name a namespace slot (namespaces.c) */
static int nsobj_kind(enum kind kind) { return kind == NS_NET ? NSOBJ_NET : kind == NS_IPC ? NSOBJ_IPC : -1; }
/* ---- net3b nsfs pins BEGIN ----
 * A bind mount of /proc/PID/ns/net (or ipc) pins the namespace itself (Linux: the nsfs inode), as `ip netns add`,
 * docker and podman expect when the process that made it is gone: mount.c rewrites the view to
 * /proc/.nsfs/<net|ipc>/<slot> and holds a reference on the slot; such a node names the namespace, not a task. */
#define PINNED_TID 0x80000000U
bool nsobj_alive(unsigned kind, unsigned slot);
static bool component(const char** path, const char* name);
static bool decimal(const char** path, uint32_t* value, bool zero);
static int resolve(const char* path, bool follow, struct node* node);
struct user_namespace* nsobj_owner(unsigned type, unsigned slot);
static bool pinned(struct node n) { return (n.tid & PINNED_TID) && nsobj_kind(n.kind) >= 0; }
static int node_ns_slot(struct node n) { return pinned(n) ? (int)(n.tid & 0xFFFFU) : task_nsobj_of(n.tid, (unsigned)nsobj_kind(n.kind)); }
static int resolve_pinned(const char* path, struct node* node) {   /* path after "/proc/.nsfs/" */
    unsigned kind; if (component(&path, "net")) kind = NSOBJ_NET; else if (component(&path, "ipc")) kind = NSOBJ_IPC; else return -2;
    /* (slot 0 is the initial namespace: docker pins it as /var/run/docker/netns/default for host-network containers) */
    uint32_t slot; if (!decimal(&path, &slot, true) || *path || slot >= 256 || !nsobj_alive(kind, slot)) return -2;
    if (!credentials_capable(credentials_current(), nsobj_owner(kind, slot), 21)) return -13;   /* CAP_SYS_ADMIN over its owner */
    node->kind = kind == NSOBJ_NET ? NS_NET : NS_IPC; node->tid = PINNED_TID | slot; return 0;
}
/* mount.c, binding `view`: a /proc/PID/ns/{net,ipc} file becomes its pinned form (out) with a reference taken;
 * returns (kind + 1) << 24 | slot, or 0 when view is something else. */
uint32_t proc_pin_namespace(const char* view, char* out) {
    struct node node; if (resolve(view, true, &node) || nsobj_kind(node.kind) < 0) return 0;
    int slot = node_ns_slot(node); if (slot < 0) return 0;
    unsigned kind = (unsigned)nsobj_kind(node.kind);
    strcpy(out, kind == NSOBJ_NET ? "/proc/.nsfs/net/" : "/proc/.nsfs/ipc/");
    char number[16]; uint_to_str((uint32_t)slot, number); strcat(out, number);
    nsobj_retain(kind, (unsigned)slot);
    return (kind + 1) << 24 | (uint32_t)slot;
}
int proc_handle_net_slot(struct proc_handle* h);
int proc_handle_net_slot(struct proc_handle* h) { return h && h->ns_kind == NSOBJ_NET ? (int)h->ns_slot : -1; }   /* netns.c: IFLA_NET_NS_FD */
void proc_pin_retain(uint32_t pin) { if (pin) nsobj_retain((pin >> 24) - 1, pin & 0xFFFFFFU); }
void proc_pin_release(uint32_t pin) { if (pin) nsobj_release((pin >> 24) - 1, pin & 0xFFFFFFU); }
/* ---- net3b nsfs pins END ---- */
static struct pid_namespace* node_pid_space(struct node node) {
    if (node.kind == NS_CHILDREN) return task_children_namespace(node.tid);
    struct pid_identity* identity = pid_lookup(node.tid, pid_namespace_root());
    return identity ? identity->space : NULL;
}
static uint64_t pid_inode(struct pid_namespace* space) { return 0x100000001ULL + space->id; }
/* /etc/resolv.conf comes from the DHCP lease while one is held (dhcp64.c); otherwise the file on disk is used. */
static bool resolv_path(const char* path) { return !strcmp(path, "/etc/resolv.conf") && native_dhcp_bound(); }
static bool kernel_proc_path(const char* path) { return (!strncmp(path, "/proc", 5) && (!path[5] || path[5] == '/')) || sysfs_path(path) || resolv_path(path); }
/* A path inside a proc/sysfs/cgroup2 mount of the caller's mount namespace (a container's /proc) names the kernel's
 * own tree (mount.c mount_virtual_path); the namespace's other mounts never do. */
bool proc_path(const char* path) { char head[64]; return kernel_proc_path(mount_virtual_head(path, head, sizeof(head))); }   /* (its beginning tells) */
void number64(uint64_t value, char* text) {
    char reversed[20]; unsigned count = 0;
    do { reversed[count++] = '0' + value % 10; value /= 10; } while (value);
    for (unsigned i = 0; i < count; i++) text[i] = reversed[count - i - 1];
    text[count] = 0;
}
static bool component(const char** path, const char* name) {
    unsigned size = strlen(name);
    if (strncmp(*path, name, size) || ((*path)[size] && (*path)[size] != '/')) return false;
    *path += size; if (**path == '/') (*path)++; return true;
}
static bool decimal(const char** path, uint32_t* value, bool zero) {
    const char* p = *path; uint64_t result = 0;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') { result = result * 10 + (unsigned)(*p++ - '0'); if (result > 0x7FFFFFFF) return false; }
    if ((*p && *p != '/') || (!zero && !result)) return false;
    *value = (uint32_t)result; *path = *p == '/' ? p + 1 : p; return true;
}
static int resolve(const char* path, bool follow, struct node* node) {
    struct pid_namespace* pid_view = mount_proc_view(path);   /* cont3 proc pidns view */
    KPATH_VIEW(view, -12); path = mount_virtual_path(path, view);
    if (!kernel_proc_path(path)) return -2;
    if (resolv_path(path)) { *node = (struct node){.kind = RESOLV}; return 0; }
    if (cgroupfs_path(path)) { *node = (struct node){.kind = CGROUPFS}; return cgroupfs_resolve(path, &node->fd, &node->tid); }
    if (sysfs_path(path)) { *node = (struct node){.kind = SYSFS}; return sysfs_resolve(path, follow, &node->fd); }
    *node = (struct node){.kind = ROOT, .view = pid_view}; path += 5; if (*path == '/') path++;
    if (!*path) return 0;
    int extension = procext_global(path);
    if (extension >= 0) { node->kind = procext_global_directory((unsigned)extension) ? EXT_DIR : EXT_FILE; node->fd = (uint32_t)extension; return 0; }
    if (component(&path, "cpuinfo")) { node->kind = CPUINFO; return *path ? -20 : 0; }
    if (component(&path, "meminfo")) { node->kind = MEMINFO; return *path ? -20 : 0; }
    if (component(&path, ".nsfs")) return resolve_pinned(path, node);   /* net3b nsfs pins */
    if (component(&path, "self")) {
        node->tid = task_pid(); if (pid_view && !view_number(pid_view, node->tid)) return -2;   /* not in that namespace */
        if (!*path && !follow) { node->kind = SELF; return 0; }
    } else if (component(&path, "thread-self")) {
        node->tid = task_tid(); if (pid_view && !view_number(pid_view, node->tid)) return -2;
        if (!*path && !follow) { node->kind = THREAD_SELF; return 0; }
    } else if (!decimal(&path, &node->tid, false) || !(node->tid = view_global(pid_view, node->tid))) return -2;
    node->group = task_process_id(node->tid);
    bool zombie = !node->group && task_zombie_process(node->tid);   /* kabi3: an exited, unreaped process (state Z) */
    if (zombie) node->group = node->tid;
    if (!node->group) return -2;
    node->kind = PROCESS;
    if (!*path) return 0;
    if (zombie) {   /* kabi3: only what describes the exit stays (stat, status, statm, cmdline, comm) */
        int index = procext_task(path);
        if (index < 0 || !procext_task_zombie((unsigned)index)) return -2;
        node->fd = (uint32_t)index; node->kind = EXT_TASK; return 0;
    }
    if (component(&path, "task")) {
        node->kind = TASKS; if (!*path) return 0;
        uint32_t tid;
        if (!decimal(&path, &tid, false) || !(tid = view_global(pid_view, tid)) || task_process_id(tid) != node->group) return -2;
        node->tid = tid; node->kind = THREAD; if (!*path) return 0;
    }
    bool info = component(&path, "fdinfo");
    if (info || component(&path, "fd")) {
        if (!task_inspect_allowed(node->tid)) return -13;
        node->kind = info ? FDINFO_DIR : FDS; if (!*path) return 0;
        if (!decimal(&path, &node->fd, true) || *path || !fd_lookup_table(task_files(node->tid), node->fd)) return -2;
        node->kind = info ? FDINFO : FD_LINK; return 0;
    }
    if (component(&path, "ns")) {
        if (!task_inspect_allowed(node->tid)) return -13;
        node->kind = NS_DIR; if (!*path) return 0;
        if (component(&path, "user")) node->kind = NS_USER;
        else if (component(&path, "net")) node->kind = NS_NET;
        else if (component(&path, "ipc")) node->kind = NS_IPC;
        else if (component(&path, "pid")) node->kind = NS_PID;
        else if (component(&path, "pid_for_children")) node->kind = NS_CHILDREN;
        else if (component(&path, "cgroup")) node->kind = NS_CGROUP;
        else if (component(&path, "mnt")) node->kind = NS_MNT;
        else if (component(&path, "uts")) node->kind = NS_UTS;
        else return -2;
        if (*path) return -2;
        if (follow && node->kind == NS_CHILDREN && !task_children_namespace(node->tid)->init) return -2;
        return 0;
    }
    if (component(&path, "uid_map")) node->kind = UID_MAP;
    else if (component(&path, "gid_map")) node->kind = GID_MAP;
    else if (component(&path, "setgroups")) node->kind = SETGROUPS;
    else if (component(&path, "exe")) { if (!task_inspect_allowed(node->tid)) return -13; node->kind = EXE; }
    else if (component(&path, "cwd")) { if (!task_inspect_allowed(node->tid)) return -13; node->kind = CWD_LINK; }
    else if (component(&path, "root")) { if (!task_inspect_allowed(node->tid)) return -13; node->kind = ROOT_LINK; }
    else if ((extension = procext_task(path)) >= 0) { node->fd = (uint32_t)extension | (node->kind == THREAD ? EXT_THREAD : 0); node->kind = EXT_TASK; return 0; }
    else return -2;
    return *path ? -2 : 0;
}
static bool directory(enum kind kind) { return kind == ROOT || kind == PROCESS || kind == TASKS || kind == THREAD || kind == FDS || kind == NS_DIR || kind == FDINFO_DIR || kind == EXT_DIR; }
static bool node_directory(struct node node) { return node.kind == SYSFS ? sysfs_directory(node.fd) : node.kind == CGROUPFS ? cgroupfs_directory(node.fd) : directory(node.kind); }
static bool magic_link(enum kind kind) { return kind == FD_LINK || kind == EXE || kind == CWD_LINK || kind == ROOT_LINK; }
static uint64_t inode(struct node node) {
    if (node.kind >= EXT_FILE) return (1ULL << 62) | (uint64_t)node.tid << 32 | (uint64_t)(node.kind - EXT_FILE) << 30 | (node.fd & 0x3FFFFFFFU) << 1 | node.fd >> 31;
    return node.kind == FD_LINK || node.kind == FDINFO ? (1ULL << 63) | (uint64_t)(node.kind == FDINFO) << 62 | (uint64_t)node.tid << 31 | node.fd : ((uint64_t)node.tid << 16) | (node.kind + 1);
}
static int fill_stat(struct node node, bool follow, struct linux_stat* stat) {
    if (node.kind == SYSFS) return sysfs_stat(node.fd, stat);
    if (node.kind == CGROUPFS) return cgroupfs_stat(node.fd, node.tid, stat);
    if (extra_ns(node.kind) >= 0 && follow) {
        if (!task_credentials(node.tid)) return -2;
        const struct ns_class* c = &ns_classes[extra_ns(node.kind)];
        memset(stat, 0, sizeof(*stat)); stat->dev = 8; stat->ino = c->inode(c->task(node.tid)); stat->mode = 0100444;
        stat->nlink = 1; stat->block_size = 4096; stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true);
        return 0;
    }
    if ((node.kind == CWD_LINK || node.kind == ROOT_LINK) && follow) {
        struct filesystem_state* fs = task_filesystem(node.tid); if (!fs) return -2;
        struct open_file* target = filesystem_directory(fs, node.kind == ROOT_LINK);
        return target ? fd_description_stat(target, stat) : disk_path_stat("/", stat);
    }
    if (node.kind == EXE && follow) {
        struct memory_file* task_exe_memory(uint32_t tid); struct memory_file* m = task_exe_memory(node.tid);
        if (m) { memory_file_stat(m, stat); return 0; }   /* exec'd from a memfd */
        if (task_executable_deleted(node.tid)) return -2;
        const char* path = task_executable(node.tid); return path ? disk_path_stat(path, stat) : -2;
    }
    if (node.kind == FD_LINK && follow) {
        struct open_file* target = fd_lookup_table(task_files(node.tid), node.fd);
        return target ? fd_description_stat(target, stat) : -2;
    }
    memset(stat, 0, sizeof(*stat)); stat->dev = 7; stat->ino = inode(node); stat->nlink = directory(node.kind) ? 2 : 1; stat->block_size = 4096;
    if (node.kind == TASKS) stat->nlink += task_thread_count(node.group);
    if (node.kind == PROCESS) stat->nlink += 4;
    if (node.kind == THREAD) stat->nlink += 3;
    if (node.kind == ROOT) for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid)) stat->nlink += !node.view || view_number(node.view, pid);
    uint32_t uid = 0, gid = 0;
    struct credentials* owner = task_credentials(node.tid);
    if (node.tid && !owner) stat->nlink = 0;
    if (owner && task_is_dumpable(node.tid)) { uid = credentials_kernel_id(owner, false, 1); gid = credentials_kernel_id(owner, true, 1); }
    stat->uid = credentials_visible_id(uid, false); stat->gid = credentials_visible_id(gid, true);
    stat->mode = directory(node.kind) ? 0040555 : 0100644;
    if (node.kind == FDINFO || node.kind == CPUINFO || node.kind == MEMINFO || node.kind == RESOLV) stat->mode = 0100444;
    if (node.kind == EXT_FILE || node.kind == EXT_TASK) stat->mode = procext_mode(node.kind == EXT_TASK, node.fd & ~EXT_THREAD);
    if (node.kind == RESOLV) {   /* size and change time of the generated contents (glibc's reload check) */
        unsigned length; uint64_t changed = native_dhcp_resolv_stamp(&length); stat->size = length;
        stat->atime = stat->mtime = stat->ctime = (int64_t)(changed / 1000000000ULL);
        stat->atime_ns = stat->mtime_ns = stat->ctime_ns = changed % 1000000000ULL;
    }
    if (magic_link(node.kind) || node.kind == SELF || node.kind == THREAD_SELF || (namespace_node(node.kind) && !follow)) stat->mode = 0120777;
    if ((node.kind == NS_PID || node.kind == NS_CHILDREN) && follow) {
        struct pid_namespace* space = node_pid_space(node); if (!space || !space->init) return -2;
        stat->dev = 8; stat->ino = pid_inode(space); stat->mode = 0100444;
        stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true);
    }
    if (node.kind == NS_USER && follow) {
        if (!owner) return -2;
        stat->dev = 8; stat->ino = namespace_id(credentials_namespace(owner)) + 1; stat->mode = 0100444;
        stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true);
    }
    if (nsobj_kind(node.kind) >= 0 && (follow || pinned(node))) {
        int slot = node_ns_slot(node); if (slot < 0) return -2;
        stat->dev = 8; stat->ino = nsobj_inode(nsobj_kind(node.kind), slot); stat->mode = 0100444; stat->nlink = 1;
        stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true);
    }
    return 0;
}
int proc_path_stat(const char* path, bool follow, struct linux_stat* stat) {
    struct node node; int error = resolve(path, follow, &node); return error ? error : fill_stat(node, follow, stat);
}
bool procext_image_file(unsigned index);
int64_t procext_image(unsigned index, struct address_space* space, uint64_t address, uint64_t count, uint64_t offset, bool write);
/* /proc/PID/{mem,environ,maps}: like Linux __mem_open/proc_maps_open (mm_access), checked against the opener and bound
 * to the address space the target runs at open. */
static bool image_node(struct node node) { return node.kind == EXT_TASK && procext_image_file(node.fd & ~EXT_THREAD); }
/* Open checks for an existing node (also on a reopen through a bound descriptor). As on Linux, O_CREAT, O_EXCL,
 * O_NOCTTY, O_TRUNC, O_APPEND and O_(D)SYNC are accepted and ignored (O_TRUNC still needs write access), O_CREAT|O_EXCL
 * is EEXIST, and an image file needs ptrace access by the opener whatever the access mode, unless the opener runs in
 * that very space (Linux mm_access); a target without one (exiting) opens as an empty file. */
static int open_check(struct node node, uint64_t flags) {
    if (node.kind == CGROUPFS) return cgroupfs_open_check(node.fd, node.tid, flags);   /* owners/modes of the cgroup files */
    if (flags & 0x200000ULL) return (flags & 0x10000) && !node_directory(node) ? -20 : 0;   /* O_PATH: locate only */
    if ((flags & 3) == 3 || (flags & ~(3ULL | 0x40ULL | 0x80ULL | 0x100ULL | 0x200ULL | 0x400ULL | 0x800ULL | 0x101000ULL |
                                       0x80000ULL | 0x10000ULL | 0x20000ULL | 0x8000ULL)) || (flags & 0x10040) == 0x10040) return -22;
    if ((flags & 0xC0) == 0xC0) return -17;
    if ((flags & 0x10000) && !node_directory(node)) return -20;
    if ((flags & 0x40) && node_directory(node)) return -21;
    if (magic_link(node.kind)) return -6;
    bool write = (flags & 3) || (flags & 0x200);
    if (node.kind == EXT_FILE && procext_namespace_limit(node.fd)) return write && !credentials_capable(credentials_current(), credentials_namespace(credentials_current()), 24) ? -13 : 0;
    if (node.kind == EXT_FILE && node.fd < NETPROC_BASE && (procext_mode(false, node.fd) & 0600) != 0400) {   /* /proc/sys/vm: root-owned modes */
        uint32_t mode = procext_mode(false, node.fd);
        bool root = credentials_kernel_id(credentials_current(), false, 3) == 0 || credentials_capable(credentials_current(), NULL, 1);
        if (((flags & 3) != 1 && (!(mode & 0400) || (!root && !(mode & 0004)))) || (write && (!(mode & 0200) || !root))) return -13;
        return 0;
    }
    if (write && node.kind != UID_MAP && node.kind != GID_MAP && node.kind != SETGROUPS && !(node.kind == SYSFS && sysfs_writable(node.fd)) &&
        !(node.kind == EXT_TASK && (procext_mode(true, node.fd & ~EXT_THREAD) & 0200)) &&
        !(node.kind == EXT_FILE && node.fd >= NETPROC_BASE && (procext_mode(false, node.fd) & 0200))) return node_directory(node) ? -21 : -13;
    if (write && node.kind == EXT_TASK) {   /* 0644 files owned by the task's euid (Linux task_dump_owner): owner or CAP_DAC_OVERRIDE (sec3 audit: any user could raise a root daemon's oom_score_adj) */
        struct credentials* owner = task_credentials(node.tid);
        uint32_t uid = owner && task_is_dumpable(node.tid) ? credentials_kernel_id(owner, false, 1) : 0;
        if (credentials_kernel_id(credentials_current(), false, 3) != uid && !credentials_capable(credentials_current(), NULL, 1)) return -13;
    }
    if (write && node.kind != SYSFS && !(node.kind == EXT_FILE && node.fd >= NETPROC_BASE) &&   /* (sysctls: netproc_write decides) */
        !task_is_dumpable(node.tid) && credentials_kernel_id(credentials_current(), false, 3) != 0 &&
        !credentials_capable(credentials_current(), NULL, 1)) return -13;
    struct address_space* image = image_node(node) ? task_space(node.tid) : NULL;
    if (image && image != space_current() && !task_inspect_allowed(node.tid)) return -13;
    if (image && image != space_current() && (procext_mode(true, node.fd & ~EXT_THREAD) & 0200)) space_touch(image);   /* mem */
    return 0;
}
/* An image file serves the bound space while any task still runs in it (Linux: mm_users); after the target's exec
 * or exit it reads and writes nothing, and a descriptor that outlives the process, its PID or its image never
 * reaches another one (the retained space cannot be reused). Usually the bound thread runs it. */
static struct proc_handle* bound_images;
static bool image_live(struct proc_handle* handle) {
    struct address_space* image = handle->image; uint32_t group = handle->node.group;
    if (task_space(handle->node.tid) == image) return true;
    for (uint32_t tid = task_next_id(group, 0); tid; tid = task_next_id(group, tid)) if (task_space(tid) == image) return true;
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid))   /* e.g. a CLONE_VM child of another process */
        for (uint32_t tid = pid == group ? 0 : task_next_id(pid, 0); tid; tid = task_next_id(pid, tid)) if (task_space(tid) == image) return true;
    return false;
}
/* Drop the dead images no I/O uses any more, so an idle descriptor does not keep an exited or exec'd image's pages,
 * mapped files and executables (ETXTBSY) alive: on every procfs open, clone, close, read and write, and from
 * process.c as soon as a space loses a task (exec, or an exited thread's resources released). */
static void release_dead_images(void) {
    for (struct proc_handle** link = &bound_images; *link;) {
        struct proc_handle* handle = *link;
        if (handle->image_users || image_live(handle)) { link = &handle->next_image; continue; }
        struct address_space* image = handle->image; *link = handle->next_image; handle->image = NULL;
        space_release(image); link = &bound_images;   /* restart: releasing may close other descriptions */
    }
}
void proc_release_dead_images(void) { release_dead_images(); }
static void image_bind(struct proc_handle* handle) {
    handle->image = image_node(handle->node) ? task_space(handle->node.tid) : NULL; handle->image_users = 0; handle->next_image = NULL;
    if (handle->image) { space_retain(handle->image); handle->next_image = bound_images; bound_images = handle; }
}
struct proc_handle* proc_open(const char* path, uint64_t flags, int* error) {
    release_dead_images();
    struct node node; bool resolved = false, link_itself = false;
    if (flags & 0x20000) {
        struct node link; *error = resolve(path, false, &link); if (*error) return NULL;
        struct linux_stat st;
        if ((flags & 0x200000) && link.kind == SYSFS && !sysfs_stat(link.fd, &st) && (st.mode & 0170000) == 0120000) { node = link; resolved = true; }   /* O_PATH|O_NOFOLLOW */
        else if (link.kind == SELF || link.kind == THREAD_SELF || magic_link(link.kind) || (namespace_node(link.kind) && !pinned(link))) {
            if (!(flags & 0x200000)) { *error = -40; return NULL; }
            node = link; resolved = true; link_itself = true;   /* abi3b: O_PATH|O_NOFOLLOW locates the (magic) link itself (Linux; LTP mount08) */
        }
    }
    if (!resolved) { *error = resolve(path, true, &node); if (*error) return NULL; }
    if ((*error = open_check(node, flags))) return NULL;
    int ns_kind = link_itself ? -1 : nsobj_kind(node.kind), ns_slot = ns_kind >= 0 ? node_ns_slot(node) : 0;
    if (ns_slot < 0) { *error = ns_slot; return NULL; }
    struct proc_handle* handle = (void*)page_alloc(); if (!handle) { *error = -12; return NULL; }
    handle->node = node; handle->link_itself = link_itself;
    handle->opener = credentials_clone(credentials_current(), false, error);
    if (!handle->opener) { page_free((uint64_t)handle); return NULL; }
    struct credentials* owner = task_credentials(node.tid);
    if (owner) {
        handle->space = credentials_namespace(owner); namespace_retain(handle->space);
    }
    if (handle->node.view) pid_namespace_retain(handle->node.view);   /* cont3 proc pidns view */
    if (!link_itself && (node.kind == NS_PID || node.kind == NS_CHILDREN)) {
        handle->pid_space = node_pid_space(node); pid_namespace_retain(handle->pid_space);
    }
    handle->ns_kind = ns_kind;
    if (ns_kind >= 0) { handle->ns_slot = (uint32_t)ns_slot; nsobj_retain((unsigned)ns_kind, handle->ns_slot); }
    if (!link_itself && extra_ns(node.kind) >= 0) { handle->extra_class = extra_ns(node.kind); handle->extra = ns_classes[handle->extra_class].get(ns_classes[handle->extra_class].task(node.tid)); }
    if ((handle->mounts = mounts_of(node))) handle->mount_event = mntns_event(handle->mounts);   /* abi3b */
    image_bind(handle);
    *error = 0; return handle;
}
struct proc_handle* proc_clone(struct proc_handle* source, uint64_t flags, int* error) {
    release_dead_images();
    if ((*error = open_check(source->node, flags))) return NULL;
    *error = -12;
    struct proc_handle* handle = (void*)page_alloc(); if (!handle) return NULL;
    *handle = *source; handle->image = NULL;
    handle->opener = credentials_clone(credentials_current(), false, error);
    if (!handle->opener) { page_free((uint64_t)handle); return NULL; }
    if (handle->space) namespace_retain(handle->space);
    if (handle->pid_space) pid_namespace_retain(handle->pid_space);
    if (handle->node.view) pid_namespace_retain(handle->node.view);
    if (handle->ns_kind >= 0) nsobj_retain(handle->ns_kind, handle->ns_slot);
    if (handle->extra) ns_classes[handle->extra_class].get(handle->extra);
    if (handle->mounts) { mntns_get(handle->mounts); handle->mount_event = mntns_event(handle->mounts); }
    image_bind(handle);   /* a reopen is a fresh open: the current image, checked above */
    *error = 0; return handle;
}
void proc_close(struct proc_handle* handle) {
    if (handle->space) namespace_release(handle->space);
    if (handle->pid_space) pid_namespace_release(handle->pid_space);
    if (handle->node.view) pid_namespace_release(handle->node.view);
    if (handle->ns_kind >= 0) nsobj_release(handle->ns_kind, handle->ns_slot);
    if (handle->extra) ns_classes[handle->extra_class].put(handle->extra);
    if (handle->mounts) mntns_put(handle->mounts);
    if (handle->image) {   /* still bound: unlink it */
        struct proc_handle** link = &bound_images; while (*link != handle) link = &(*link)->next_image;
        *link = handle->next_image; space_release(handle->image);
    }
    credentials_destroy(handle->opener); page_free((uint64_t)handle);
    release_dead_images();
}
int proc_process_directory(struct proc_handle* handle, uint32_t* tid) {   /* kabi3: a /proc/<pid> directory's process (pidfd_send_signal) */
    if (!handle || handle->node.kind != PROCESS) return -9;
    *tid = handle->node.group; return 0;   /* (the process: /proc/thread-self resolves to its thread group too) */
}
int proc_descriptor_path(struct proc_handle* handle, char* result, unsigned capacity) {
    struct node node = handle->node; char text[96] = "/proc", number[24];
    if (node.kind == SYSFS) return sysfs_node_path(node.fd, result, capacity);
    if (node.kind == CGROUPFS) return cgroupfs_node_path(node.fd, result, capacity);
    if (handle->link_itself && namespace_node(node.kind)) {   /* abi3b: the link, not the namespace it leads to */
        strcat(text, "/"); number64(node.tid, number); strcat(text, number); strcat(text, "/ns/");
        strcat(text, extra_ns(node.kind) >= 0 ? ns_classes[extra_ns(node.kind)].name : node.kind == NS_USER ? "user" : node.kind == NS_PID ? "pid" :
                     node.kind == NS_CHILDREN ? "pid_for_children" : node.kind == NS_NET ? "net" : "ipc");
    } else if (handle->extra) {
        const struct ns_class* c = &ns_classes[handle->extra_class];
        strcpy(text, c->name); strcat(text, ":["); number64(c->inode(handle->extra), number); strcat(text, number); strcat(text, "]");
    } else if (node.kind == NS_USER) {
        strcpy(text, "user:["); number64(namespace_id(handle->space) + 1, number); strcat(text, number); strcat(text, "]");
    } else if (handle->ns_kind >= 0) {
        strcpy(text, node.kind == NS_NET ? "net:[" : "ipc:["); number64(nsobj_inode(handle->ns_kind, handle->ns_slot), number);
        strcat(text, number); strcat(text, "]");
    } else if (node.kind == NS_PID || node.kind == NS_CHILDREN) {
        strcpy(text, "pid:["); number64(pid_inode(handle->pid_space), number); strcat(text, number); strcat(text, "]");
    } else if (node.kind == RESOLV) strcpy(text, "/etc/resolv.conf");
    else if (node.kind == SELF) strcat(text, "/self");
    else if (node.kind == THREAD_SELF) strcat(text, "/thread-self");
    else if (node.kind == CPUINFO) strcat(text, "/cpuinfo");
    else if (node.kind == MEMINFO) strcat(text, "/meminfo");
    else if (node.kind == EXT_FILE || node.kind == EXT_DIR) {
        unsigned length; const char* name = procext_global_path(node.fd, &length);
        strcat(text, "/"); unsigned at = strlen(text); if (at + length >= sizeof(text)) return -36;
        memcpy(text + at, name, length); text[at + length] = 0;
    }
    else if (node.kind != ROOT) {
        strcat(text, "/"); number64(node.kind == THREAD ? node.group : node.tid, number); strcat(text, number);
        if (node.kind == THREAD) { strcat(text, "/task/"); number64(node.tid, number); strcat(text, number); }
        else if (node.kind == TASKS) strcat(text, "/task");
        else if (node.kind == FDS) strcat(text, "/fd");
        else if (node.kind == FDINFO_DIR || node.kind == FDINFO) {
            strcat(text, "/fdinfo");
            if (node.kind == FDINFO) { strcat(text, "/"); number64(node.fd, number); strcat(text, number); }
        }
        else if (node.kind == FD_LINK) { strcat(text, "/fd/"); number64(node.fd, number); strcat(text, number); }   /* abi3b: O_PATH|O_NOFOLLOW links */
        else if (node.kind == EXE) strcat(text, "/exe");
        else if (node.kind == CWD_LINK) strcat(text, "/cwd");
        else if (node.kind == ROOT_LINK) strcat(text, "/root");
        else if (node.kind == NS_DIR) strcat(text, "/ns");
        else if (node.kind == FD_LINK) { strcat(text, "/fd/"); number64(node.fd, number); strcat(text, number); }
        else if (magic_link(node.kind)) strcat(text, node.kind == EXE ? "/exe" : node.kind == CWD_LINK ? "/cwd" : "/root");
        else if (node.kind == UID_MAP) strcat(text, "/uid_map");
        else if (node.kind == GID_MAP) strcat(text, "/gid_map");
        else if (node.kind == SETGROUPS) strcat(text, "/setgroups");
        else if (node.kind == EXT_TASK) {
            if (node.fd & EXT_THREAD) { strcpy(text, "/proc/"); number64(node.group, number); strcat(text, number); strcat(text, "/task/"); number64(node.tid, number); strcat(text, number); }
            strcat(text, "/"); strcat(text, procext_task_name(node.fd & ~EXT_THREAD));
        }
    }
    unsigned size = strlen(text); if (size >= capacity) return -36;
    memcpy(result, text, size + 1); return size;
}
/* abi3b: ioctl(PROCMAP_QUERY) on /proc/PID/maps (Linux 6.11 do_procmap_query): the bound space's VMA at query_addr (or
 * the next one with PROCMAP_QUERY_COVERING_OR_NEXT_VMA), filtered by the VMA_* permission bits and FILE_BACKED_VMA;
 * the name is copied when vma_name_size/vma_name_addr ask for it (ENAMETOOLONG when it does not fit), no build ids. */
int space_map_query(struct address_space* space, uint64_t addr, bool next, unsigned want, bool file_only, uint64_t out[8], char* name, unsigned capacity);
int64_t proc_maps_query(struct proc_handle* handle, uint64_t argument) {
    if (handle->node.kind != EXT_TASK || (handle->node.fd & ~EXT_THREAD) != 6 /* MAPS (procext.c) */) return -25;
    uint64_t q[13]; memset(q, 0, sizeof(q));
    uint64_t size; if (!accessible(argument, 8, false) || copy_from_user(&size, (const void*)argument, 8)) return -14;
    if (size < 104) return -22;   /* through build_id_addr (v1) */
    if (size > 4096) return -7;
    if (!accessible(argument, size, true) || copy_from_user(q, (const void*)argument, 104)) return -14;
    for (uint64_t at = 104; at < size; at++) if (uget8(argument + at)) return -7;   /* unknown tail must be zero */
    uint64_t flags = q[1], addr = q[2]; uint32_t name_size = (uint32_t)q[10], build_id_size = (uint32_t)(q[10] >> 32); uint64_t name_addr = q[11];
    if (flags & ~0x3FULL) return -22;
    if (!!name_size != !!name_addr || build_id_size) return -22;   /* (no build ids here) */
    if (!handle->image || !image_live(handle)) return -3;
    uint64_t out[8]; KPATH(name, -12);
    int error = space_map_query(handle->image, addr, flags & 0x10, (unsigned)(flags & 15), flags & 0x20, out, name, FAT32_PATH_MAX); if (error) return error;
    q[3] = out[0]; q[4] = out[1]; q[5] = out[2]; q[6] = 4096; q[7] = out[3]; q[8] = out[4];
    q[9] = out[5] | out[6] << 32;   /* dev_major, dev_minor */
    uint32_t length = name[0] ? (uint32_t)strlen(name) + 1 : 0;
    if (name_size) {
        if (length > name_size) return -36;
        if (length && (!accessible(name_addr, length, true) || copy_to_user((void*)name_addr, name, length))) return -14;
    }
    q[10] = length;   /* vma_name_size out, build_id_size 0 */
    return copy_to_user((void*)argument, q, 104) ? -14 : 0;
}
bool proc_handle_link_itself(struct proc_handle* handle) { return handle && handle->link_itself; }   /* abi3b (mount.c) */
/* setns(2) on an opened /proc/PID/ns/<type> file: the namespace bound at open (namespaces.c checks and installs). */
int proc_setns(struct proc_handle* handle, uint64_t nstype) {
    switch (handle->node.kind) {
    case NS_USER: return handle->space && !handle->link_itself ? namespace_setns(0x10000000UL, 0, handle->space, NULL, nstype) : -22;
    case NS_PID: case NS_CHILDREN: return namespace_setns(0x20000000UL, 0, NULL, handle->pid_space, nstype);
    case NS_NET: return namespace_setns(0x40000000UL, handle->ns_slot, NULL, NULL, nstype);
    case NS_IPC: return namespace_setns(0x08000000UL, handle->ns_slot, NULL, NULL, nstype);
    case NS_CGROUP: case NS_MNT: case NS_UTS: {
        const struct ns_class* c = &ns_classes[handle->extra_class];
        return (nstype && nstype != c->flag) || !handle->extra ? -22 : c->setns(handle->extra);
    }
    default: return -22;
    }
}
/* abi3b: nsfs ioctls on an opened /proc/PID/ns/<type> (Linux ns_ioctl): NS_GET_NSTYPE, NS_GET_OWNER_UID (user namespaces;
 * others EINVAL), NS_GET_MNTNS_ID (mount namespaces: the id statmount reports), NS_GET_PARENT (pid and user namespaces;
 * others EINVAL) and NS_GET_USERNS: a new descriptor when the answer is the caller's own namespace or (pid) one below it,
 * EPERM when it lies outside what the caller may see (an ancestor, or the initial namespace's absent parent). */
struct user_namespace* namespace_parent_of(struct user_namespace* space);
uint32_t namespace_owner_uid(struct user_namespace* space);
int kernel_open_path(char* path, uint64_t flags, uint64_t mode);
static int64_t open_ns_file(const char* text) { KPATH(path, -12); strcpy(path, text); return kernel_open_path(path, 0x80000, 0); }   /* O_RDONLY|O_CLOEXEC */
static int64_t user_ns_answer(struct user_namespace* answer) {
    struct user_namespace* own = credentials_namespace(credentials_current());
    if (!answer) return -1;   /* the initial namespace has no parent: EPERM */
    for (struct user_namespace* s = own; s; s = namespace_parent_of(s)) if (s == answer && s != own) return -1;   /* an ancestor of the caller's */
    if (answer == own) return open_ns_file("/proc/self/ns/user");
    return -1;   /* (a namespace below the caller's without a task to name it here: EPERM) */
}
static int64_t owner_answer(struct user_namespace* owner) {   /* a recorded owner (NULL: the initial namespace) */
    struct user_namespace* own = credentials_namespace(credentials_current());
    return user_ns_answer(owner ? owner : namespace_parent_of(own) ? NULL : own);
}
int64_t proc_ns_ioctl(struct proc_handle* handle, uint64_t command, uint64_t argument) {
    enum kind k = handle->node.kind;
    if (!namespace_node(k) || handle->link_itself) return -25;   /* ENOTTY */
    uint64_t type = k == NS_USER ? 0x10000000ULL : k == NS_PID || k == NS_CHILDREN ? 0x20000000ULL : k == NS_NET ? 0x40000000ULL : k == NS_IPC ? 0x08000000ULL : ns_classes[extra_ns(k)].flag;
    switch (command) {
    case 0xB703: return (int64_t)type;                                   /* NS_GET_NSTYPE */
    case 0xB704:                                                         /* NS_GET_OWNER_UID */
        if (k != NS_USER || !handle->space) return -22;
        if (!accessible(argument, 4, true)) return -14;
        return uput32(argument, credentials_visible_id(namespace_owner_uid(handle->space), false)) ? -14 : 0;
    case 0x8008B705:                                                     /* NS_GET_MNTNS_ID */
        if (k != NS_MNT || !handle->extra) return -22;
        if (!accessible(argument, 8, true)) return -14;
        return uput64(argument, mntns_inode(handle->extra)) ? -14 : 0;
    case 0xB702:                                                         /* NS_GET_PARENT */
        if (k == NS_USER) return user_ns_answer(namespace_parent_of(handle->space));
        if (k == NS_PID || k == NS_CHILDREN) {
            struct pid_namespace* space = handle->pid_space; if (!space) return -22;
            struct pid_namespace *parent = space->parent, *own = task_pid_namespace();
            if (!parent) return -1;
            struct pid_namespace* p = parent; while (p && p != own) p = p->parent;
            if (!p) return -1;                                           /* above the caller's namespace: EPERM (Linux pidns_get_parent) */
            if (parent == own) return open_ns_file("/proc/self/ns/pid");
            if (!parent->init) return -1;
            char text[48] = "/proc/", number[24]; number64(parent->init, number); strcat(text, number); strcat(text, "/ns/pid");   /* (its init, numbered in the caller's view) */
            return open_ns_file(text);
        }
        return -22;
    case 0xB701:                                                         /* NS_GET_USERNS: the owning user namespace */
        if (k == NS_USER) return user_ns_answer(namespace_parent_of(handle->space));
        if ((k == NS_PID || k == NS_CHILDREN) && handle->pid_space) return user_ns_answer(handle->pid_space->owner);
        if (handle->ns_kind >= 0) return owner_answer(nsobj_owner((unsigned)handle->ns_kind, handle->ns_slot));
        if (handle->extra) return owner_answer(ns_classes[handle->extra_class].owner(handle->extra));
        return -22;
    }
    return -25;
}
int proc_stat(struct proc_handle* handle, struct linux_stat* stat) {
    if (handle->link_itself) return fill_stat(handle->node, false, stat);   /* abi3b: O_PATH|O_NOFOLLOW - the link */
    if (handle->extra) {
        memset(stat, 0, sizeof(*stat)); stat->dev = 8; stat->ino = ns_classes[handle->extra_class].inode(handle->extra);
        stat->mode = 0100444; stat->nlink = 1; stat->block_size = 4096;
        stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true); return 0;
    }
    if (handle->pid_space) {
        memset(stat, 0, sizeof(*stat)); stat->dev = 8; stat->ino = pid_inode(handle->pid_space);
        stat->mode = 0100444; stat->nlink = 1; stat->block_size = 4096;
        stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true); return 0;
    }
    if (handle->ns_kind >= 0) {
        memset(stat, 0, sizeof(*stat)); stat->dev = 8; stat->ino = nsobj_inode(handle->ns_kind, handle->ns_slot);
        stat->mode = 0100444; stat->nlink = 1; stat->block_size = 4096;
        stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true); return 0;
    }
    if (handle->node.kind == NS_USER && handle->space) {
        memset(stat, 0, sizeof(*stat)); stat->dev = 8; stat->ino = namespace_id(handle->space) + 1;
        stat->mode = 0100444; stat->nlink = 1; stat->block_size = 4096;
        stat->uid = credentials_visible_id(0, false); stat->gid = credentials_visible_id(0, true); return 0;
    }
    return fill_stat(handle->node, true, stat);
}
bool proc_handle_link(struct proc_handle* handle) {   /* kernel.c: readlinkat(fd, "") */
    struct node node = handle->node; struct linux_stat st;
    return handle->link_itself || (node.kind == SYSFS && !sysfs_stat(node.fd, &st) && (st.mode & 0170000) == 0120000);
}
static int copy_text(const char* text, unsigned length, uint64_t* skip, uint64_t address, uint64_t capacity, uint64_t* copied) {
    if (*skip >= length) { *skip -= length; return 0; }
    unsigned count = length - (unsigned)*skip; if (count > capacity - *copied) count = (unsigned)(capacity - *copied);
    if (count && !accessible(address + *copied, count, true)) return -14;
    if (count && copy_to_user((void*)(address + *copied), text + *skip, count)) return -14;
    *copied += count; *skip = 0; return 0;
}
static void cpu_field(char* text, const char* key, uint32_t value) {
    char number[12]; uint_to_str(value, number); strcat(text, key); strcat(text, "\t: "); strcat(text, number); strcat(text, "\n");
}
static void cpu_text(char text[1024]) {
    uint32_t a, b, c, d; char vendor[13], brand[49] = {0};
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    memcpy(vendor, &b, 4); memcpy(vendor + 4, &d, 4); memcpy(vendor + 8, &c, 4); vendor[12] = 0;
    /* NexusOS currently schedules only the boot CPU; identity comes from its actual CPUID. */
    strcpy(text, "processor\t: 0\nvendor_id\t: "); strcat(text, vendor); strcat(text, "\n");
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    unsigned family = (a >> 8) & 15, model = (a >> 4) & 15;
    if (family == 6 || family == 15) model |= ((a >> 16) & 15) << 4;
    if (family == 15) family += (a >> 20) & 255;
    cpu_field(text, "cpu family", family); cpu_field(text, "model", model); cpu_field(text, "stepping", a & 15);
    cpu_field(text, "apicid", b >> 24); cpu_field(text, "initial apicid", b >> 24);
    strcat(text, "flags\t\t:");
    if (d & 1) strcat(text, " fpu"); if (d & (1u << 4)) strcat(text, " tsc");
    if (d & (1u << 15)) strcat(text, " cmov"); if (d & (1u << 23)) strcat(text, " mmx");
    if (d & (1u << 24)) strcat(text, " fxsr"); if (d & (1u << 25)) strcat(text, " sse"); if (d & (1u << 26)) strcat(text, " sse2");
    if (c & 1) strcat(text, " pni"); if (c & (1u << 9)) strcat(text, " ssse3");
    if (c & (1u << 19)) strcat(text, " sse4_1"); if (c & (1u << 20)) strcat(text, " sse4_2");
    if (c & (1u << 23)) strcat(text, " popcnt"); if (c & (1u << 25)) strcat(text, " aes"); if (c & (1u << 30)) strcat(text, " rdrand");
    if (c & (1u << 31)) strcat(text, " hypervisor");   /* kabi3: X86_FEATURE_HYPERVISOR (CPUID.1:ECX[31]) as Linux lists it */
    /* AVX/XSAVE are not advertised until the scheduler saves the extended state. */
    strcat(text, "\n");
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
    if (a >= 0x80000004u) {
        for (unsigned i = 0; i < 3; i++) {
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000002u + i), "c"(0));
            memcpy(brand + i * 16, &a, 4); memcpy(brand + i * 16 + 4, &b, 4); memcpy(brand + i * 16 + 8, &c, 4); memcpy(brand + i * 16 + 12, &d, 4);
        }
        strcat(text, "model name\t: "); strcat(text, brand); strcat(text, "\n");
    }
    strcat(text, "\n");
}
/* I/O on an image file: the space bound at open while a task still runs in it, else nothing (Linux: mmget_not_zero
 * fails); image_users keeps it bound across a sleep in the copy. */
static int64_t image_io(struct proc_handle* handle, uint64_t address, uint64_t count, uint64_t offset, bool write) {
    if (!handle->image || !image_live(handle)) return 0;
    handle->image_users++;
    int64_t result = procext_image(handle->node.fd & ~EXT_THREAD, handle->image, address, count, offset, write);
    handle->image_users--; return result;
}
int64_t proc_read(struct proc_handle* handle, uint64_t address, uint64_t count, uint64_t offset) {
    enum kind kind = handle->node.kind;
    release_dead_images();
    if (image_node(handle->node)) return image_io(handle, address, count, offset, false);
    if (kind == SYSFS) return sysfs_read(handle->node.fd, address, count, offset);
    if (kind == CGROUPFS) return cgroupfs_read(handle->node.fd, handle->node.tid, address, count, offset);
    if (directory(kind)) return -21;
    if (handle->mounts) handle->mount_event = mntns_event(handle->mounts);   /* abi3b: a read clears EPOLLPRI */
    if (kind == EXT_FILE || kind == EXT_TASK)
        return procext_read(kind == EXT_TASK, handle->node.fd & ~EXT_THREAD, handle->node.tid, (handle->node.fd & EXT_THREAD) != 0, address, count, offset);
    if (kind != UID_MAP && kind != GID_MAP && kind != SETGROUPS && kind != FDINFO && kind != CPUINFO && kind != MEMINFO && kind != RESOLV) return -22;
    if (!count) return 0;
    if (!user_range(address, count)) return -14;
    uint64_t copied = 0;
    if (kind == RESOLV) {
        char text[512]; unsigned length = native_dhcp_resolv(text, sizeof(text)); uint64_t skip = offset;
        int error = copy_text(text, length, &skip, address, count, &copied); return error ? error : (int64_t)copied;
    }
    if (kind == MEMINFO) {   /* reclaim.c: the Linux field set, swap included */
        char* text = (void*)page_alloc(); if (!text) return -12;
        int length = reclaim_proc_text("meminfo", text, 4096);
        int error = length < 0 ? length : copy_text(text, (unsigned)length, &offset, address, count, &copied);
        page_free((uint64_t)text); return error ? error : (int64_t)copied;
    }
    if (kind == CPUINFO) {
        char text[1024]; cpu_text(text);
        int error = copy_text(text, strlen(text), &offset, address, count, &copied); return error ? error : (int64_t)copied;
    }
    if (kind == FDINFO) {
        if (!task_inspect_allowed(handle->node.tid)) return -13;
        uint64_t values[4]; int error = fd_information(task_files(handle->node.tid), handle->node.fd, values);
        if (error) return error;
        char text[160] = "pos:\t", number[24], reversed[24]; number64(values[0], number); strcat(text, number);
        strcat(text, "\nflags:\t0"); unsigned n = 0;
        do { reversed[n++] = '0' + (values[1] & 7); values[1] >>= 3; } while (values[1]);
        for (unsigned i = 0; i < n; i++) number[i] = reversed[n - 1 - i]; number[n] = 0; strcat(text, number);
        strcat(text, "\nmnt_id:\t"); number64(values[2], number); strcat(text, number);
        strcat(text, "\nino:\t"); number64(values[3], number); strcat(text, number); strcat(text, "\n");
        char* full = (char*)arena_alloc(65536); if (!full) return -12;   /* + the type's lines (fdinfo.c) */
        strcpy(full, text); unsigned length = strlen(full);
        length += fd_information_text(task_files(handle->node.tid), handle->node.fd, full + length, 65536 - length);
        error = copy_text(full, length, &offset, address, count, &copied); arena_free((uint64_t)full, 65536);
        return error ? error : (int64_t)copied;
    }
    if (kind == SETGROUPS) {
        const char* text = namespace_groups_allowed(handle->space) ? "allow\n" : "deny\n";
        int error = copy_text(text, strlen(text), &offset, address, count, &copied); return error ? error : (int64_t)copied;
    }
    for (unsigned i = 0; copied < count; i++) {
        uint32_t values[3];
        if (!namespace_mapping(handle->space, credentials_namespace(handle->opener), kind == GID_MAP, i, values)) break;
        char line[40], number[12]; line[0] = 0;
        for (unsigned j = 0; j < 3; j++) { uint_to_str(values[j], number); strcat(line, number); strcat(line, j == 2 ? "\n" : " "); }
        int error = copy_text(line, strlen(line), &offset, address, count, &copied); if (error) return copied ? (int64_t)copied : error;
    }
    return copied;
}
int64_t proc_write(struct proc_handle* handle, uint64_t address, uint64_t count, uint64_t offset) {
    release_dead_images();
    if (image_node(handle->node)) return image_io(handle, address, count, offset, true);
    if (handle->node.kind == EXT_TASK) return procext_write(handle->node.fd & ~EXT_THREAD, handle->node.tid, address, count);
    if (handle->node.kind == SYSFS) return sysfs_write(handle->node.fd, address, count);
    if (handle->node.kind == CGROUPFS) return cgroupfs_write(handle->node.fd, handle->node.tid, address, count);
    if (handle->node.kind == EXT_FILE && handle->node.fd >= NETPROC_BASE) return procext_write(handle->node.fd, 0, address, count);   /* sysctl */
    if (handle->node.kind == EXT_FILE && procext_namespace_limit(handle->node.fd)) {
        char value[32]; if (!count) return 0; if (count >= sizeof(value)) return -22;
        if (copy_from_user(value, (const void*)address, count)) return -14;
        value[count] = 0; int error = namespace_write_limit(handle->opener, value); return error ? error : (int64_t)count;
    }
    if (handle->node.kind == EXT_FILE) return procext_write_global(handle->node.fd, address, count);
    if (handle->node.kind != UID_MAP && handle->node.kind != GID_MAP && handle->node.kind != SETGROUPS) return -13;
    if (!count || count >= 4096) return -22;
    if (!accessible(address, count, false)) return -14;
    char text[4096]; copy_from_user(text, (void*)address, count);
    return handle->node.kind == SETGROUPS ? namespace_write_groups(handle->space, handle->opener, text, count, offset) :
        namespace_write_map(handle->space, handle->opener, handle->node.kind == GID_MAP, text, count, offset);
}
int proc_directory(struct proc_handle* handle, uint64_t position, struct directory_item* item) {
    struct node node = handle->node;
    if (node.kind == SYSFS) return sysfs_entry(node.fd, position, item);
    if (node.kind == CGROUPFS) return cgroupfs_entry(node.fd, node.tid, position, item);
    if (!directory(node.kind)) return -20;
    if (node.tid && !task_credentials(node.tid)) return -2;
    if ((node.kind == FDS || node.kind == FDINFO_DIR) && !task_inspect_allowed(node.tid)) return -13;
    memset(item, 0, sizeof(*item)); item->next = position + 1; item->type = 4;
    if (position < 2) { strcpy(item->name, position ? ".." : "."); item->inode = position ? 1 : inode(node); return 1; }
    if (node.kind == ROOT) {
        if (position < 4) { strcpy(item->name, position == 2 ? "self" : "thread-self"); item->type = 10; item->inode = position; return 1; }
        if (position == 4) { strcpy(item->name, "cpuinfo"); item->type = 8; item->inode = inode((struct node){.kind = CPUINFO}); return 1; }
        if (position == 5) { strcpy(item->name, "meminfo"); item->type = 8; item->inode = inode((struct node){.kind = MEMINFO}); return 1; }
        bool directory_child; unsigned child;
        if (position >= 0x40000000ULL) {   /* global procext entries follow the process directories */
            if (!procext_global_child(-1, position - 0x40000000ULL, item->name, &directory_child, &child)) return 0;
            item->type = directory_child ? 4 : 8; item->inode = inode((struct node){.kind = directory_child ? EXT_DIR : EXT_FILE, .fd = child}); return 1;
        }
        uint32_t pid = position - 6 > 0x7FFFFFFF ? 0 : task_next_id(0, position - 6);
        while (pid && node.view && !view_number(node.view, pid)) pid = task_next_id(0, pid);   /* cont3: only that namespace's tasks */
        if (!pid) {
            if (!procext_global_child(-1, 0, item->name, &directory_child, &child)) return 0;
            item->next = 0x40000001ULL; item->type = directory_child ? 4 : 8;
            item->inode = inode((struct node){.kind = directory_child ? EXT_DIR : EXT_FILE, .fd = child}); return 1;
        }
        uint_to_str(view_number(node.view, pid), item->name); item->next = (uint64_t)pid + 6; item->inode = inode((struct node){.kind = PROCESS, .tid = pid}); return 1;
    }
    if (node.kind == TASKS) {
        if (position - 2 > 0x7FFFFFFF) return 0;
        uint32_t tid = task_next_id(node.group, position - 2);
        while (tid && node.view && !view_number(node.view, tid)) tid = task_next_id(node.group, tid);
        if (!tid) return 0;
        uint_to_str(view_number(node.view, tid), item->name); item->next = (uint64_t)tid + 2; item->inode = inode((struct node){.kind = THREAD, .tid = tid}); return 1;
    }
    if (node.kind == FDS || node.kind == FDINFO_DIR) {
        if (position - 2 > 0x7FFFFFFF) return 0;
        int fd = fd_next_number(task_files(node.tid), position - 2); if (fd < 0) return 0;
        uint_to_str((uint32_t)fd, item->name); item->next = (uint64_t)fd + 3; item->type = node.kind == FDS ? 10 : 8;
        item->inode = inode((struct node){.kind = node.kind == FDS ? FD_LINK : FDINFO, .tid = node.tid, .fd = fd}); return 1;
    }
    if (node.kind == NS_DIR) {
        if (position > 9) return 0;
        const char* names[] = {"user", "ipc", "net", "pid", "pid_for_children", "cgroup", "mnt", "uts"};
        const enum kind kinds[] = {NS_USER, NS_IPC, NS_NET, NS_PID, NS_CHILDREN, NS_CGROUP, NS_MNT, NS_UTS};
        strcpy(item->name, names[position - 2]); item->type = 10;
        item->inode = inode((struct node){.kind = kinds[position - 2], .tid = node.tid}); return 1;
    }
    if (node.kind == EXT_DIR) {
        bool directory_child; unsigned child;
        if (!procext_global_child((int)node.fd, position - 2, item->name, &directory_child, &child)) return 0;
        item->type = directory_child ? 4 : 8; item->inode = inode((struct node){.kind = directory_child ? EXT_DIR : EXT_FILE, .fd = child}); return 1;
    }
    const char* names[] = {"task", "fd", "uid_map", "gid_map", "setgroups", "ns", "exe", "fdinfo", "cwd", "root"};
    const enum kind kinds[] = {TASKS, FDS, UID_MAP, GID_MAP, SETGROUPS, NS_DIR, EXE, FDINFO_DIR, CWD_LINK, ROOT_LINK};
    uint64_t index = position - 2 + (node.kind == THREAD);
    if (index >= 10) {
        const char* name = index - 10 < 0x10000 ? procext_task_name((unsigned)(index - 10)) : NULL; if (!name) return 0;
        strcpy(item->name, name); item->type = 8;
        item->inode = inode((struct node){.kind = EXT_TASK, .tid = node.tid, .fd = (uint32_t)(index - 10) | (node.kind == THREAD ? EXT_THREAD : 0)}); return 1;
    }
    strcpy(item->name, names[index]); node.kind = kinds[index]; item->inode = inode(node);
    item->type = directory(node.kind) ? 4 : magic_link(node.kind) ? 10 : 8; return 1;
}
int proc_readlink(const char* path, char* result, unsigned capacity) {
    struct node node; int error = resolve(path, false, &node); if (error) return error;
    if (node.kind == SYSFS) return sysfs_readlink(node.fd, result, capacity);
    if (node.kind == CGROUPFS) return -22;
    KPATH(text, -12); char value[24];   /* abi3b: /proc/PID/exe, cwd, root name PATH_MAX paths */
    if (extra_ns(node.kind) >= 0) {
        if (!task_credentials(node.tid)) return -2;
        const struct ns_class* c = &ns_classes[extra_ns(node.kind)];
        strcpy(text, c->name); strcat(text, ":["); number64(c->inode(c->task(node.tid)), value); strcat(text, value); strcat(text, "]");
    } else if (node.kind == SELF) number64(view_number(node.view, task_pid()), text);   /* cont3: in the mount's pid namespace */
    else if (node.kind == THREAD_SELF) {
        number64(view_number(node.view, task_pid()), text); strcat(text, "/task/"); number64(view_number(node.view, task_tid()), value); strcat(text, value);
    }
    else if (node.kind == NS_USER) {
        struct credentials* owner = task_credentials(node.tid); if (!owner) return -2;
        strcpy(text, "user:["); number64(namespace_id(credentials_namespace(owner)) + 1, value); strcat(text, value); strcat(text, "]");
    } else if (nsobj_kind(node.kind) >= 0) {
        int slot = node_ns_slot(node); if (slot < 0) return -2;
        strcpy(text, node.kind == NS_NET ? "net:[" : "ipc:["); number64(nsobj_inode(nsobj_kind(node.kind), slot), value);
        strcat(text, value); strcat(text, "]");
    } else if (node.kind == NS_PID || node.kind == NS_CHILDREN) {
        struct pid_namespace* space = node_pid_space(node); if (!space || !space->init) return -2;
        strcpy(text, "pid:["); number64(pid_inode(space), value); strcat(text, value); strcat(text, "]");
    } else if (node.kind == EXE) {
        const char* name = task_executable(node.tid); if (!name) return -2; strcpy(text, filesystem_visible_path(name));
        if (task_executable_deleted(node.tid)) {
            if (strlen(text) + 10 >= FAT32_PATH_MAX) return -36;
            strcat(text, " (deleted)");
        }
    } else if (node.kind == CWD_LINK || node.kind == ROOT_LINK) {
        struct filesystem_state* fs = task_filesystem(node.tid); if (!fs) return -2;
        struct open_file* directory = filesystem_directory(fs, node.kind == ROOT_LINK);
        if (directory) return fd_description_path(directory, result, capacity);
        strcpy(text, filesystem_visible_path(filesystem_path(fs, node.kind == ROOT_LINK)));
    } else if (node.kind == FD_LINK) {
        struct open_file* file = fd_lookup_table(task_files(node.tid), node.fd);
        return file ? fd_description_path(file, result, capacity) : -2;
    } else return -22;
    unsigned size = strlen(text); if (size >= capacity) return -36;
    memcpy(result, text, size + 1); return size;
}
/* /proc/PID/fd/N: the open file it names (kernel.c reopens a pipe through it), else NULL */
struct open_file* proc_fd_object(const char* path) {
    struct node node; if (resolve(path, true, &node) || node.kind != FD_LINK) return NULL;
    return fd_lookup_table(task_files(node.tid), node.fd);
}
int proc_magic_target(const char* path, char* result, unsigned capacity, struct open_file** bound) {
    struct node node; int error = resolve(path, false, &node); if (error) return error;
    if (!magic_link(node.kind)) return 0;
    const char* target = NULL; *bound = NULL;
    if (node.kind == FD_LINK) {
        *bound = fd_lookup_table(task_files(node.tid), node.fd); if (!*bound) return -2;
        target = fd_internal_path(*bound); if (target[0] != '/') { *bound = NULL; return 0; }
    } else if (node.kind == EXE) {
        struct memory_file* task_exe_memory(uint32_t tid); struct memory_file* m = task_exe_memory(node.tid);
        struct open_file* kernel_memory_description(struct memory_file* memory, const char* path);
        if (m) { target = task_executable(node.tid); if (!target) return -2; *bound = kernel_memory_description(m, target); }   /* a memfd image: reopen it */
        /* shortcut: opening an unlinked executable needs a retained proc magic target. */
        else if (task_executable_deleted(node.tid)) return -2;
        else target = task_executable(node.tid);
    }
    else {
        struct filesystem_state* fs = task_filesystem(node.tid); if (!fs) return -2;
        *bound = filesystem_directory(fs, node.kind == ROOT_LINK);
        target = filesystem_path(fs, node.kind == ROOT_LINK);
    }
    if (!target) return -2;
    if (strlen(target) >= capacity) return -36;
    strcpy(result, target); return 1;
}
/* clone3 CLONE_INTO_CGROUP (pidfd.c): the cgroup an open cgroup2 directory names, NULL otherwise */
struct cgroup* proc_cgroup_directory(struct proc_handle* handle) {
    return handle && handle->node.kind == CGROUPFS ? cgroupfs_directory_of(handle->node.fd, handle->node.tid) : NULL;
}
