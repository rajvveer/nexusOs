/* cgroup v2: the unified hierarchy (Linux Documentation/admin-guide/cgroup-v2.rst) at /sys/fs/cgroup.
 *
 * The filesystem is served through proc.c's handle layer (node kind CGROUPFS): a node is (cgroup id << 8) | file,
 * file 0 = the directory, and the handle keeps the cgroup's generation so a descriptor of a removed cgroup never
 * reaches a new one with the same id (ENODEV, as Linux kernfs after removal). mkdir/rmdir/chown/chmod arrive from
 * kernel.c. Mount options are those of a systemd host: nsdelegate, memory_recursiveprot.
 *
 * Membership is per thread (struct task.cgroup in process.c); in domain cgroups all threads of a process are
 * together, threaded subtrees hold single threads (cgroup.threads). Counts per cgroup: live threads/processes
 * (populated, cgroup.procs) and pids (threads until reaped, hierarchical, pids.max checked at fork).
 *
 * Controllers: cpuset (cpus/mems + effective, the pick skips CPUs outside the set), cpu (group scheduling with
 * hierarchical virtual time and cpu.weight, cpu.idle, cpu.max bandwidth: a group out of quota is throttled until its
 * period ends; cpu.stat), io (io.stat per device from the block layer, io.max token buckets, io.weight recorded),
 * memory (every frame carries the memcg tag of the cgroup charged for it: user pages, page cache, kernel pages taken
 * while a task of the group runs; memory.max refuses user pages, then the group is reclaimed alone and its own OOM
 * killer runs; memory.high is reclaimed at the return to user mode; min/low protect a group from global reclaim; swap
 * charges per slot), pids. cgroup namespaces (CLONE_NEWCGROUP, setns) root /proc/PID/cgroup and cgroup2 mounts.
 *
 * Delegation (Linux rules): files and directories of a new cgroup belong to its creator; writing cgroup.procs needs
 * write access to the destination's cgroup.procs (open) and to the common ancestor's cgroup.procs; with nsdelegate
 * both cgroups must be inside the writer's cgroup namespace (ENOENT) and a namespace root's files other than
 * cgroup.procs/threads/subtree_control are not writable from inside it (EPERM). No internal processes: a non-root
 * domain with controllers in cgroup.subtree_control holds no processes (EBUSY both ways). */
#include "native.h"
#include "cgroup.h"
#include "swap.h"
#include "uaccess.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

#define CG_MAX 4096U                    /* cgroups (ids 0..CG_MAX-1, 0 = root) */
#define PAGE 4096ULL
#define NOLIMIT (~0ULL)
#define CAP_DAC_OVERRIDE 1
#define CAP_DAC_READ_SEARCH 2
#define CAP_FOWNER 3
#define CAP_CHOWN 0
#define CAP_SYS_ADMIN 21
#define CAP_SYS_RESOURCE 24
#define MAY_EXEC 1
#define MAY_WRITE 2
#define MAY_READ 4
enum { CT_CPUSET, CT_CPU, CT_IO, CT_MEMORY, CT_PIDS, CT_COUNT };
#define CT_ALL ((1u << CT_COUNT) - 1)
#define CT_THREADED ((1u << CT_CPUSET) | (1u << CT_CPU) | (1u << CT_PIDS))   /* may be enabled in threaded subtrees */
static const char* const ctrl_names[CT_COUNT] = {"cpuset", "cpu", "io", "memory", "pids"};
enum { DOMAIN, THREADED, DOMAIN_THREADED, DOMAIN_INVALID };
static const char* const type_names[] = {"domain", "threaded", "domain threaded", "domain invalid"};
enum { EV_LOW, EV_HIGH, EV_MAX, EV_OOM, EV_OOM_KILL, EV_OOM_GROUP_KILL, EV_COUNT };
static const char* const mem_event_names[EV_COUNT] = {"low", "high", "max", "oom", "oom_kill", "oom_group_kill"};
#define IO_DEVICES 8

struct cg_owner { uint8_t file; uint16_t mode; uint32_t uid, gid; };
struct cg_io { uint64_t dev, rbytes, wbytes, rios, wios, dbytes, dios; uint64_t rbps, wbps, riops, wiops; uint64_t r_at, w_at, ri_at, wi_at; };
struct cgroup {
    struct cgroup *parent, *children, *sibling;
    void* bpf;                                       /* BPF_CGROUP_DEVICE programs attached here (bpf.c) */
    uint32_t id, generation, depth, references;      /* references: live and zombie tasks, namespaces, the tree */
    char name[256];
    uint32_t uid, gid, file_uid, file_gid; uint16_t mode;
    struct cg_owner owners[12]; unsigned owner_count;
    uint8_t subtree_control, type;
    bool removed;
    uint32_t nr_threads, nr_populated;               /* live threads here; live threads in the subtree */
    uint64_t max_depth, max_descendants; uint32_t nr_descendants;
    bool freeze;                                     /* cgroup.freeze of this cgroup */
    uint64_t usage_ns;                               /* cpu.stat usage, hierarchical */
    /* pids */
    uint64_t pids_max, pids_current, pids_peak, pids_events, pids_events_local;
    /* cpu */
    uint32_t weight; bool idle; uint64_t quota, period, burst;
    uint64_t vruntime, child_min;
    uint64_t period_start, nr_periods, nr_throttled, throttled_ns, throttle_since; bool throttled, period_active;
    int64_t runtime;                                 /* what is left of cpu.max: below 0 the group ran past it and pays that back first */
    /* memory (pages), hierarchical counters */
    uint64_t mem_usage, mem_peak, mem_kind[4], swap_usage, swap_peak;
    uint64_t mem_min, mem_low, mem_high, mem_max, swap_max, swap_high;
    uint64_t mem_events[EV_COUNT], mem_events_local[EV_COUNT], swap_events_max, swap_events_fail, swap_events_high;
    bool oom_group;
    /* io */
    uint32_t io_weight; struct cg_io io[IO_DEVICES];
    /* cpuset */
    uint64_t cpus, mems;                             /* 0: inherit */
    char cpus_text[64], mems_text[16];
};
struct cgroup_ns { uint32_t references; uint64_t inode; struct cgroup* root; struct user_namespace* owner; };

volatile bool cgroup_tracking, cgroup_sched_on, cgroup_return_work, memcg_on;
static struct cgroup root_cgroup;
static struct cgroup* table[CG_MAX];
static uint32_t generations[CG_MAX];
static unsigned live_cgroups;
static struct cgroup_ns init_ns = {1, 0xEFFFFFFBU, &root_cgroup, NULL};
static uint64_t next_ns_inode = 0xF0100000ULL;
static unsigned cpu_users, freeze_users, memory_users, high_users, protect_users;   /* cgroups with cpu/cpuset, frozen, memory, memory.high, min/low */
static int freeze_channel;

struct cgroup* task_cgroup(uint32_t tid);              /* process.c */
void task_cgroup_assign(uint32_t tid, struct cgroup* cg);
struct cgroup* task_cgroup_running(void);
struct cgroup_ns* task_cgroup_ns(uint32_t tid);
void task_cgroup_ns_assign(struct cgroup_ns* ns);
void task_cgroup_kick(struct cgroup* cg);              /* running tasks of cg re-enter the kernel (IPI) */
void task_cgroup_clocks(void);
bool task_cgroup_parked(uint32_t tid);
int task_oom_kill(uint32_t pid);
bool credentials_in_group(struct credentials* credentials, uint32_t gid, bool real);
bool credentials_id_mapped(uint32_t kernel_id, bool group);
bool reclaim_cgroup_shrink(unsigned pages, unsigned priority);   /* reclaim.c: one scoped round */
int task_wait_channel_killable(void* channel);
uint64_t task_min_vruntime(void);
static bool block_device_number_known(uint64_t major, uint64_t minor);

struct cgroup* cgroup_root(void) { return &root_cgroup; }
unsigned cgroup_count(void) { return live_cgroups; }

/* ---- small helpers ---- */
static bool descendant(const struct cgroup* cg, const struct cgroup* ancestor) {
    for (; cg; cg = cg->parent) if (cg == ancestor) return true;
    return false;
}
static struct cgroup* common_ancestor(struct cgroup* a, struct cgroup* b) {
    while (!descendant(b, a)) a = a->parent;
    return a;
}
static unsigned enabled_controllers(const struct cgroup* cg) {   /* cgroup.controllers */
    return cg->parent ? cg->parent->subtree_control : CT_ALL;
}
static bool controller_on(const struct cgroup* cg, unsigned ct) { return cg->parent && (cg->parent->subtree_control & (1u << ct)); }
static struct cgroup* domain_of(struct cgroup* cg) {            /* the threaded domain (thread root) of a threaded cgroup */
    while (cg->parent && cg->type == THREADED) cg = cg->parent;
    return cg;
}
static uint64_t parse_failed = 0;
static int parse_u64(const char** p, uint64_t* value) {
    const char* s = *p; uint64_t v = 0;
    if (*s < '0' || *s > '9') return -22;
    while (*s >= '0' && *s <= '9') { if (v > (NOLIMIT - 9) / 10) return -34; v = v * 10 + (uint64_t)(*s++ - '0'); }
    *value = v; *p = s; return 0;
}
static const char* skip_space(const char* p) { while (*p == ' ' || *p == '\t') p++; return p; }
static bool line_end(const char* p) { p = skip_space(p); return !*p || (*p == '\n' && !p[1]); }
/* "max" or a byte count with an optional K/M/G/T suffix (memparse), in pages (rounded down) or bytes */
static int parse_limit(const char* text, bool bytes_to_pages, uint64_t* value) {
    const char* p = skip_space(text);
    if (!strncmp(p, "max", 3)) { if (!line_end(p + 3)) return -22; *value = NOLIMIT; return 0; }
    uint64_t v; int e = parse_u64(&p, &v); if (e) return e;
    unsigned shift = 0;
    if (*p == 'k' || *p == 'K') shift = 10; else if (*p == 'm' || *p == 'M') shift = 20; else if (*p == 'g' || *p == 'G') shift = 30; else if (*p == 't' || *p == 'T') shift = 40;
    if (shift) { p++; if (v > (NOLIMIT >> shift)) return -34; v <<= shift; }
    if (!line_end(p)) return -22;
    *value = bytes_to_pages ? v / PAGE : v; return 0;
}
/* cpuset lists "0-3,5" (bits < 64) */
static int parse_list(const char* text, uint64_t* mask) {
    const char* p = skip_space(text); uint64_t m = 0;
    if (line_end(p)) { *mask = 0; return 0; }
    for (;;) {
        uint64_t a, b; if (parse_u64(&p, &a)) return -22; b = a;
        if (*p == '-') { p++; if (parse_u64(&p, &b) || b < a) return -22; }
        if (b >= 64) return -22;
        for (uint64_t i = a; i <= b; i++) m |= 1ULL << i;
        if (*p == ',') { p++; continue; }
        if (!line_end(p)) return -22;
        break;
    }
    *mask = m; return 0;
}
static unsigned list_text(uint64_t mask, char* out, unsigned capacity) {
    unsigned n = 0; out[0] = 0;
    for (unsigned i = 0; i < 64; i++) {
        if (!(mask >> i & 1)) continue;
        unsigned j = i; while (j + 1 < 64 && (mask >> (j + 1) & 1)) j++;
        n = kfmt(out, capacity, n, n ? ",%u" : "%u", i);
        if (j > i) n = kfmt(out, capacity, n, "-%u", j);
        i = j;
    }
    return n;
}

/* ---- permissions (kernfs inode_permission with the cgroup's owners) ---- */
static bool capable_wrt(unsigned capability, uint32_t uid, uint32_t gid) {
    struct credentials* c = credentials_current();
    return credentials_capable(c, credentials_namespace(c), capability) && credentials_id_mapped(uid, false) && credentials_id_mapped(gid, true);
}
static int permission(uint32_t uid, uint32_t gid, uint16_t mode, bool directory, unsigned mask) {
    struct credentials* c = credentials_current();
    uint32_t fsuid = credentials_kernel_id(c, false, 3);
    unsigned perm = fsuid == uid ? (mode >> 6) & 7 : credentials_in_group(c, gid, false) ? (mode >> 3) & 7 : mode & 7;
    if ((perm & mask) == mask) return 0;
    if (capable_wrt(CAP_DAC_OVERRIDE, uid, gid) && (!(mask & MAY_EXEC) || directory || (mode & 0111))) return 0;
    if (!(mask & MAY_WRITE) && capable_wrt(CAP_DAC_READ_SEARCH, uid, gid) && (!(mask & MAY_EXEC) || directory)) return 0;
    return -13;
}

/* ---- files ---- */
#define F_ROOT 1u        /* only in the root */
#define F_NONROOT 2u     /* never in the root */
#define F_DELEGATE 4u    /* writable from inside a namespace whose root this cgroup is (nsdelegate) */
enum {
    FL_CONTROLLERS, FL_SUBTREE, FL_PROCS, FL_THREADS, FL_TYPE, FL_EVENTS, FL_MAX_DEPTH, FL_MAX_DESC, FL_STAT, FL_FREEZE, FL_KILL,
    FL_CPU_STAT, FL_CPU_WEIGHT, FL_CPU_NICE, FL_CPU_MAX, FL_CPU_BURST, FL_CPU_IDLE,
    FL_CPUSET_CPUS, FL_CPUSET_MEMS, FL_CPUSET_CPUS_EFF, FL_CPUSET_MEMS_EFF, FL_CPUSET_PARTITION,
    FL_IO_STAT, FL_IO_MAX, FL_IO_WEIGHT,
    FL_MEM_CURRENT, FL_MEM_MIN, FL_MEM_LOW, FL_MEM_HIGH, FL_MEM_MAX, FL_MEM_PEAK, FL_MEM_EVENTS, FL_MEM_EVENTS_LOCAL, FL_MEM_STAT,
    FL_MEM_OOM_GROUP, FL_MEM_RECLAIM, FL_SWAP_CURRENT, FL_SWAP_MAX, FL_SWAP_HIGH, FL_SWAP_PEAK, FL_SWAP_EVENTS,
    FL_PIDS_MAX, FL_PIDS_CURRENT, FL_PIDS_EVENTS, FL_PIDS_EVENTS_LOCAL, FL_PIDS_PEAK,
    FL_COUNT
};
struct cg_file { const char* name; uint16_t mode; int8_t controller; uint8_t flags; };
static const struct cg_file files[FL_COUNT] = {
    [FL_CONTROLLERS] = {"cgroup.controllers", 0444, -1, 0}, [FL_SUBTREE] = {"cgroup.subtree_control", 0644, -1, F_DELEGATE},
    [FL_PROCS] = {"cgroup.procs", 0644, -1, F_DELEGATE}, [FL_THREADS] = {"cgroup.threads", 0644, -1, F_DELEGATE},
    [FL_TYPE] = {"cgroup.type", 0644, -1, F_NONROOT}, [FL_EVENTS] = {"cgroup.events", 0444, -1, F_NONROOT},
    [FL_MAX_DEPTH] = {"cgroup.max.depth", 0644, -1, 0}, [FL_MAX_DESC] = {"cgroup.max.descendants", 0644, -1, 0},
    [FL_STAT] = {"cgroup.stat", 0444, -1, 0}, [FL_FREEZE] = {"cgroup.freeze", 0644, -1, F_NONROOT},
    [FL_KILL] = {"cgroup.kill", 0200, -1, F_NONROOT}, [FL_CPU_STAT] = {"cpu.stat", 0444, -1, 0},
    [FL_CPU_WEIGHT] = {"cpu.weight", 0644, CT_CPU, F_NONROOT}, [FL_CPU_NICE] = {"cpu.weight.nice", 0644, CT_CPU, F_NONROOT},
    [FL_CPU_MAX] = {"cpu.max", 0644, CT_CPU, F_NONROOT}, [FL_CPU_BURST] = {"cpu.max.burst", 0644, CT_CPU, F_NONROOT},
    [FL_CPU_IDLE] = {"cpu.idle", 0644, CT_CPU, F_NONROOT},
    [FL_CPUSET_CPUS] = {"cpuset.cpus", 0644, CT_CPUSET, F_NONROOT}, [FL_CPUSET_MEMS] = {"cpuset.mems", 0644, CT_CPUSET, F_NONROOT},
    [FL_CPUSET_CPUS_EFF] = {"cpuset.cpus.effective", 0444, CT_CPUSET, 0}, [FL_CPUSET_MEMS_EFF] = {"cpuset.mems.effective", 0444, CT_CPUSET, 0},
    [FL_CPUSET_PARTITION] = {"cpuset.cpus.partition", 0644, CT_CPUSET, F_NONROOT},
    [FL_IO_STAT] = {"io.stat", 0444, CT_IO, 0}, [FL_IO_MAX] = {"io.max", 0644, CT_IO, F_NONROOT}, [FL_IO_WEIGHT] = {"io.weight", 0644, CT_IO, F_NONROOT},
    [FL_MEM_CURRENT] = {"memory.current", 0444, CT_MEMORY, F_NONROOT}, [FL_MEM_MIN] = {"memory.min", 0644, CT_MEMORY, F_NONROOT},
    [FL_MEM_LOW] = {"memory.low", 0644, CT_MEMORY, F_NONROOT}, [FL_MEM_HIGH] = {"memory.high", 0644, CT_MEMORY, F_NONROOT},
    [FL_MEM_MAX] = {"memory.max", 0644, CT_MEMORY, F_NONROOT}, [FL_MEM_PEAK] = {"memory.peak", 0644, CT_MEMORY, F_NONROOT},
    [FL_MEM_EVENTS] = {"memory.events", 0444, CT_MEMORY, F_NONROOT}, [FL_MEM_EVENTS_LOCAL] = {"memory.events.local", 0444, CT_MEMORY, F_NONROOT},
    [FL_MEM_STAT] = {"memory.stat", 0444, CT_MEMORY, 0}, [FL_MEM_OOM_GROUP] = {"memory.oom.group", 0644, CT_MEMORY, F_NONROOT},
    [FL_MEM_RECLAIM] = {"memory.reclaim", 0200, CT_MEMORY, F_NONROOT}, [FL_SWAP_CURRENT] = {"memory.swap.current", 0444, CT_MEMORY, F_NONROOT},
    [FL_SWAP_MAX] = {"memory.swap.max", 0644, CT_MEMORY, F_NONROOT}, [FL_SWAP_HIGH] = {"memory.swap.high", 0644, CT_MEMORY, F_NONROOT},
    [FL_SWAP_PEAK] = {"memory.swap.peak", 0644, CT_MEMORY, F_NONROOT}, [FL_SWAP_EVENTS] = {"memory.swap.events", 0444, CT_MEMORY, F_NONROOT},
    [FL_PIDS_MAX] = {"pids.max", 0644, CT_PIDS, F_NONROOT}, [FL_PIDS_CURRENT] = {"pids.current", 0444, CT_PIDS, F_NONROOT},
    [FL_PIDS_EVENTS] = {"pids.events", 0444, CT_PIDS, F_NONROOT}, [FL_PIDS_EVENTS_LOCAL] = {"pids.events.local", 0444, CT_PIDS, F_NONROOT},
    [FL_PIDS_PEAK] = {"pids.peak", 0444, CT_PIDS, F_NONROOT},
};
static bool file_visible(const struct cgroup* cg, unsigned f) {
    const struct cg_file* d = &files[f];
    if ((d->flags & F_ROOT) && cg->parent) return false;
    if ((d->flags & F_NONROOT) && !cg->parent) return false;
    if (d->controller < 0) return true;
    if (!cg->parent) return true;   /* the root's controller files (stat/effective) */
    return controller_on(cg, (unsigned)d->controller);
}
static void file_owner(const struct cgroup* cg, unsigned f, uint32_t* uid, uint32_t* gid, uint16_t* mode) {
    *uid = cg->file_uid; *gid = cg->file_gid; *mode = files[f].mode;
    for (unsigned i = 0; i < cg->owner_count; i++) if (cg->owners[i].file == f) { *uid = cg->owners[i].uid; *gid = cg->owners[i].gid; *mode = cg->owners[i].mode; }
}
static struct cg_owner* owner_slot(struct cgroup* cg, unsigned f) {
    for (unsigned i = 0; i < cg->owner_count; i++) if (cg->owners[i].file == f) return &cg->owners[i];
    if (cg->owner_count >= sizeof(cg->owners) / sizeof(cg->owners[0])) return NULL;
    struct cg_owner* o = &cg->owners[cg->owner_count++];
    o->file = (uint8_t)f; o->uid = cg->file_uid; o->gid = cg->file_gid; o->mode = files[f].mode; return o;
}

/* ---- the tree ---- */
static struct cgroup* by_node(uint32_t node, uint32_t generation) {
    uint32_t id = node >> 8;
    if (id >= CG_MAX) return NULL;
    struct cgroup* cg = table[id];
    return cg && !cg->removed && cg->generation == generation ? cg : NULL;
}
static struct cgroup* child_named(struct cgroup* cg, const char* name, unsigned length) {
    for (struct cgroup* c = cg->children; c; c = c->sibling) if (strlen(c->name) == length && !strncmp(c->name, name, length)) return c;
    return NULL;
}
/* struct cgroup has its own slab: its pages belong to the hierarchy (kernel.c run_image counts them with the background
 * pages), not to the process that made the group - a slice or a busy group outlives its creator. */
_Static_assert(sizeof(struct cgroup) <= 2016, "struct cgroup must fit a kslab slot");
static struct kslab cgroup_slab = {.size = (sizeof(struct cgroup) + 7) & ~7U};
uint64_t cgroup_hierarchy_pages(void) { return cgroup_slab.pages; }
static void get_cgroup(struct cgroup* cg) { cg->references++; }
static void put_cgroup(struct cgroup* cg) {
    if (!cg->references) panic("cgroup reference underflow");
    if (--cg->references || cg == &root_cgroup) return;
    if (!cg->removed) panic("live cgroup lost its references");
    struct cgroup* parent = cg->parent;
    table[cg->id] = NULL; generations[cg->id] = cg->generation + 1;
    kslab_free(&cgroup_slab, cg);
    if (parent) put_cgroup(parent);
}
/* the scheduling group of a task's cgroup: nearest ancestor-or-self with the cpu controller (else the root) */
static struct cgroup* sched_group(struct cgroup* cg) {
    while (cg->parent && !controller_on(cg, CT_CPU)) cg = cg->parent;
    return cg;
}
static struct cgroup* memcg_of(struct cgroup* cg) {
    while (cg && cg->parent && !controller_on(cg, CT_MEMORY)) cg = cg->parent;
    return cg && cg->parent ? cg : NULL;
}
static void recount_flags(void) {
    cgroup_sched_on = cpu_users != 0;
    cgroup_return_work = freeze_users != 0 || high_users != 0;
    memcg_on = memory_users != 0;
    cgroup_tracking = live_cgroups > 1;
}

/* ---- freezer ---- */
static bool freeze_effective(const struct cgroup* cg) {
    for (; cg; cg = cg->parent) if (cg->freeze) return true;
    return false;
}
static bool subtree_frozen(struct cgroup* cg);
static bool live_tasks_frozen(struct cgroup* cg) {
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid))
        for (uint32_t tid = task_next_id(pid, 0); tid; tid = task_next_id(pid, tid))
            if (task_cgroup(tid) == cg && !task_cgroup_parked(tid)) {
                struct task_info info; if (task_info(tid, true, &info) && info.state == 'R') return false;
            }
    return true;
}
static bool subtree_frozen(struct cgroup* cg) {
    if (!freeze_effective(cg) || !live_tasks_frozen(cg)) return false;
    for (struct cgroup* c = cg->children; c; c = c->sibling) if (!subtree_frozen(c)) return false;
    return true;
}
static void kick_subtree(struct cgroup* cg) {
    task_cgroup_kick(cg);
    for (struct cgroup* c = cg->children; c; c = c->sibling) kick_subtree(c);
}
/* trap64 at the return to user mode: park while the task's cgroup is frozen (a fatal signal or exit ends it), and
 * reclaim a memory.high excess. */
static bool memcg_high_work(struct cgroup* cg);
void task_cgroup_set_parked(bool parked);
bool cgroup_user_return(void) {
    struct cgroup* cg = task_cgroup_running(); bool slept = false;
    if (!cg || cg == &root_cgroup) return false;
    while (freeze_users && freeze_effective(cg) && !task_exiting()) {
        task_cgroup_set_parked(true); slept = true;
        int e = task_wait_channel_killable(&freeze_channel);
        task_cgroup_set_parked(false);
        if (e < 0) break;
        cg = task_cgroup_running(); if (!cg) return slept;
    }
    if (high_users && memcg_high_work(cg)) slept = true;
    return slept;
}

/* ---- membership ---- */
static void populated_add(struct cgroup* cg, int delta) {
    for (struct cgroup* g = cg; g; g = g->parent) g->nr_populated += (uint32_t)delta;
}
static void pids_charge(struct cgroup* cg, int delta) {
    for (struct cgroup* g = cg; g; g = g->parent) {
        g->pids_current += (uint64_t)(int64_t)delta;
        if (g->pids_current > g->pids_peak) g->pids_peak = g->pids_current;
    }
}
int cgroup_fork_prepare(struct cgroup* parent, struct cgroup* into, bool thread, struct cgroup** out) {
    struct cgroup* cg = into ? into : parent ? parent : &root_cgroup;
    if (cg->removed) return -19;
    for (struct cgroup* g = cg; g; g = g->parent)
        if (g->pids_max != NOLIMIT && g->pids_current + 1 > g->pids_max) {
            g->pids_events_local++;
            for (struct cgroup* h = g; h; h = h->parent) h->pids_events++;
            return -11;
        }
    (void)thread;
    pids_charge(cg, 1); get_cgroup(cg); *out = cg; return 0;
}
void cgroup_fork_cancel(struct cgroup* cg) { pids_charge(cg, -1); put_cgroup(cg); }
void cgroup_fork_commit(struct cgroup* cg, bool new_process) {
    (void)new_process; cg->nr_threads++; populated_add(cg, 1);
}
void cgroup_task_exit(struct cgroup* cg, bool last_thread) {
    (void)last_thread;
    if (!cg) return;
    if (cg->nr_threads) cg->nr_threads--;
    populated_add(cg, -1);
}
void cgroup_task_release(struct cgroup* cg) { if (!cg) return; pids_charge(cg, -1); put_cgroup(cg); }
/* Move one live thread (process.c holds its cgroup pointer). */
static void move_thread(uint32_t tid, struct cgroup* to) {
    struct cgroup* from = task_cgroup(tid); if (!from || from == to) return;
    if (from->nr_threads) from->nr_threads--;
    populated_add(from, -1); pids_charge(from, -1);
    to->nr_threads++;
    populated_add(to, 1); pids_charge(to, 1);
    get_cgroup(to); task_cgroup_assign(tid, to); put_cgroup(from);
}
static bool has_processes(struct cgroup* cg) { return cg->nr_threads != 0; }

/* ---- namespaces ---- */
struct cgroup_ns* cgroup_ns_root(void) { return &init_ns; }
struct cgroup_ns* cgroup_ns_get(struct cgroup_ns* ns) { if (!ns) ns = &init_ns; ns->references++; return ns; }
void cgroup_ns_put(struct cgroup_ns* ns) {
    if (!ns || !ns->references) panic("cgroup namespace reference underflow");
    if (--ns->references || ns == &init_ns) return;
    put_cgroup(ns->root); if (ns->owner) namespace_release(ns->owner);
    kfree(ns, sizeof(*ns));
}
struct cgroup_ns* cgroup_ns_new(struct cgroup* at, int* error) {
    struct cgroup_ns* ns = kalloc(sizeof(*ns)); if (!ns) { *error = -12; return NULL; }
    ns->references = 1; ns->inode = next_ns_inode++; ns->root = at ? at : &root_cgroup; get_cgroup(ns->root);
    ns->owner = credentials_namespace(credentials_current()); namespace_retain(ns->owner);
    *error = 0; return ns;
}
uint64_t cgroup_ns_inode(struct cgroup_ns* ns) { return ns ? ns->inode : init_ns.inode; }
int cgroup_ns_setns(struct cgroup_ns* target) {
    struct credentials* c = credentials_current();
    if (!credentials_capable(c, target->owner, CAP_SYS_ADMIN) || !credentials_capable(c, credentials_namespace(c), CAP_SYS_ADMIN)) return -1;
    task_cgroup_ns_assign(target); return 0;
}
static struct cgroup* current_ns_root(void) { struct cgroup_ns* ns = task_cgroup_ns(task_tid()); return ns ? ns->root : &root_cgroup; }

/* ---- paths ---- */
static unsigned path_of(struct cgroup* cg, struct cgroup* base, char* out, unsigned capacity) {
    /* cg relative to base ("/" for base itself); outside base: "/.." for each level up to the common ancestor */
    struct cgroup* common = common_ancestor(base, cg);
    unsigned n = 0; out[0] = 0;
    for (struct cgroup* g = base; g != common; g = g->parent) n = kfmt(out, capacity, n, "/..");
    struct cgroup* chain[64]; unsigned depth = 0;
    for (struct cgroup* g = cg; g != common && depth < 64; g = g->parent) chain[depth++] = g;
    while (depth) n = kfmt(out, capacity, n, "/%s", chain[--depth]->name);
    if (!n) n = kfmt(out, capacity, 0, "/");
    return n;
}
/* below /sys/fs/cgroup, except the v1 devices hierarchy at /sys/fs/cgroup/devices (devices_cgroup.h, through sysfs.c) */
bool cgroupfs_path(const char* path) { return !strncmp(path, "/sys/fs/cgroup", 14) && (!path[14] || path[14] == '/') && !CG_PATH(path); }
int cgroupfs_resolve(const char* path, uint32_t* node, uint32_t* generation) {
    if (!cgroupfs_path(path)) return -2;
    const char* p = path + 14; struct cgroup* cg = &root_cgroup;
    while (*p == '/') p++;
    while (*p) {
        const char* part = p; while (*p && *p != '/') p++;
        unsigned length = (unsigned)(p - part); while (*p == '/') p++;
        if (permission(cg->uid, cg->gid, cg->mode, true, MAY_EXEC)) return -13;
        struct cgroup* child = child_named(cg, part, length);
        if (child) { cg = child; continue; }
        if (*p) return -2;
        for (unsigned f = 0; f < FL_COUNT; f++)
            if (file_visible(cg, f) && strlen(files[f].name) == length && !strncmp(files[f].name, part, length)) {
                *node = cg->id << 8 | (f + 1); *generation = cg->generation; return 0;
            }
        return -2;
    }
    *node = cg->id << 8; *generation = cg->generation; return 0;
}
bool cgroupfs_directory(uint32_t node) { return (node & 0xFF) == 0; }
int cgroupfs_node_path(uint32_t node, char* out, unsigned capacity) {
    uint32_t id = node >> 8; struct cgroup* cg = id < CG_MAX ? table[id] : NULL; if (!cg) return -2;
    char text[1024]; unsigned n = kfmt(text, sizeof(text), 0, "/sys/fs/cgroup");
    char tail[1024]; path_of(cg, &root_cgroup, tail, sizeof(tail));
    if (cg != &root_cgroup) n = kfmt(text, sizeof(text), n, "%s", tail);
    if (node & 0xFF) n = kfmt(text, sizeof(text), n, "/%s", files[(node & 0xFF) - 1].name);
    if (n + 1 >= sizeof(text) || n >= capacity) return -36;
    memcpy(out, text, n + 1); return (int)n;
}
int cgroupfs_stat(uint32_t node, uint32_t generation, struct linux_stat* st) {
    struct cgroup* cg = by_node(node, generation); if (!cg) return -2;
    memset(st, 0, sizeof(*st));
    st->dev = CGROUP_DEV; st->ino = 0x100000ULL + node; st->block_size = 4096;
    uint32_t uid, gid; uint16_t mode;
    if (node & 0xFF) { file_owner(cg, (node & 0xFF) - 1, &uid, &gid, &mode); st->mode = 0100000 | mode; st->nlink = 1; st->size = 0; }
    else { uid = cg->uid; gid = cg->gid; mode = cg->mode; st->mode = 0040000 | mode; st->nlink = 2; for (struct cgroup* c = cg->children; c; c = c->sibling) st->nlink++; }
    st->uid = credentials_visible_id(uid, false); st->gid = credentials_visible_id(gid, true);
    uint64_t now = native_realtime_ns(); st->atime = st->mtime = st->ctime = (int64_t)(now / 1000000000ULL);
    return 0;
}
int cgroupfs_open_check(uint32_t node, uint32_t generation, uint64_t flags) {
    struct cgroup* cg = by_node(node, generation); if (!cg) return -19;
    bool directory = cgroupfs_directory(node);
    if (flags & 0x200000ULL) return (flags & 0x10000) && !directory ? -20 : 0;   /* O_PATH */
    if ((flags & 3) == 3 || (flags & 0x10040) == 0x10040) return -22;
    if ((flags & 0xC0) == 0xC0) return -17;
    if ((flags & 0x10000) && !directory) return -20;
    bool write = (flags & 3) || (flags & 0x200);
    if (directory) return write ? -21 : permission(cg->uid, cg->gid, cg->mode, true, MAY_READ);
    unsigned f = (node & 0xFF) - 1; uint32_t uid, gid; uint16_t mode; file_owner(cg, f, &uid, &gid, &mode);
    unsigned mask = ((flags & 3) != 1 ? MAY_READ : 0) | (write ? MAY_WRITE : 0);
    int e = permission(uid, gid, mode, false, mask); if (e) return e;
    if (write && !(mode & 0222)) return -13;
    if ((flags & 3) != 1 && !(files[f].mode & 0444)) return -13;   /* write-only files (cgroup.kill, memory.reclaim) */
    return 0;
}
int cgroupfs_entry(uint32_t node, uint32_t generation, uint64_t position, struct directory_item* item) {
    struct cgroup* cg = by_node(node, generation); if (!cg) return -2;
    if (!cgroupfs_directory(node)) return -20;
    memset(item, 0, sizeof(*item)); item->next = position + 1;
    if (position < 2) { strcpy(item->name, position ? ".." : "."); item->type = 4; item->inode = 0x100000ULL + node; return 1; }
    uint64_t f = position - 2;
    for (; f < FL_COUNT; f++) if (file_visible(cg, (unsigned)f)) {
        strcpy(item->name, files[f].name); item->type = 8; item->inode = 0x100000ULL + (cg->id << 8 | (uint32_t)(f + 1));
        item->next = f + 3; return 1;
    }
    uint64_t after = position >= 2 + FL_COUNT ? position - 2 - FL_COUNT : 0;   /* children by id */
    struct cgroup* best = NULL;
    for (struct cgroup* c = cg->children; c; c = c->sibling) if (c->id >= after && (!best || c->id < best->id)) best = c;
    if (!best) {   /* last in the root: the v1 devices hierarchy's directory */
        if (cg != &root_cgroup || after > CG_MAX) return 0;
        strcpy(item->name, "devices"); item->type = 4; item->inode = CG_BASE; item->next = 2 + FL_COUNT + CG_MAX + 1; return 1;
    }
    strcpy(item->name, best->name); item->type = 4; item->inode = 0x100000ULL + (best->id << 8);
    item->next = 2 + FL_COUNT + best->id + 1; return 1;
}

/* ---- text output ---- */
struct out { char* text; unsigned at, capacity; };
#define OUT_CAPACITY 16384u
static void put_line(struct out* o, const char* format, uint64_t value) { o->at = kfmt(o->text, o->capacity, o->at, format, value); }
static void limit_text(struct out* o, uint64_t value, bool pages) {
    if (value == NOLIMIT) o->at = kfmt(o->text, o->capacity, o->at, "max\n");
    else o->at = kfmt(o->text, o->capacity, o->at, "%lu\n", pages ? value * PAGE : value);
}
static void procs_text(struct cgroup* cg, struct out* o, bool threads) {
    struct pid_namespace* reader = task_pid_namespace();
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid)) {
        bool listed = false;
        for (uint32_t tid = task_next_id(pid, 0); tid; tid = task_next_id(pid, tid)) {
            if (task_cgroup(tid) != cg) continue;
            uint32_t id = threads ? tid : pid;
            struct pid_identity* identity = pid_lookup(id, pid_namespace_root());
            uint32_t visible = identity ? pid_number(identity, reader) : 0;
            if (!visible) continue;
            if (!threads && listed) continue;
            listed = true; o->at = kfmt(o->text, o->capacity, o->at, "%u\n", visible);
            if (o->at + 16 >= o->capacity) return;
        }
    }
}
static uint64_t cpu_effective(struct cgroup* cg) {
    uint64_t all = cpu_count >= 64 ? ~0ULL : (1ULL << cpu_count) - 1;
    uint64_t mask = all;
    struct cgroup* chain[64]; unsigned depth = 0;
    for (struct cgroup* g = cg; g && depth < 64; g = g->parent) chain[depth++] = g;
    while (depth) { struct cgroup* g = chain[--depth]; if (g->parent && controller_on(g, CT_CPUSET) && g->cpus && (mask & g->cpus)) mask &= g->cpus; }
    return mask ? mask : all;
}
static void io_stat_text(struct cgroup* cg, struct out* o) {
    for (unsigned i = 0; i < IO_DEVICES; i++) {
        struct cg_io* d = &cg->io[i];
        if (!d->dev || !(d->rbytes | d->wbytes | d->rios | d->wios)) continue;
        o->at = kfmt(o->text, o->capacity, o->at, "%u:%u rbytes=%lu wbytes=%lu rios=%lu wios=%lu dbytes=%lu dios=%lu\n",
                     (unsigned)(d->dev >> 20), (unsigned)(d->dev & 0xFFFFF), d->rbytes, d->wbytes, d->rios, d->wios, d->dbytes, d->dios);
    }
}
static void io_max_text(struct cgroup* cg, struct out* o) {
    for (unsigned i = 0; i < IO_DEVICES; i++) {
        struct cg_io* d = &cg->io[i];
        if (!d->dev || (d->rbps == NOLIMIT && d->wbps == NOLIMIT && d->riops == NOLIMIT && d->wiops == NOLIMIT)) continue;
        o->at = kfmt(o->text, o->capacity, o->at, "%u:%u", (unsigned)(d->dev >> 20), (unsigned)(d->dev & 0xFFFFF));
        const char* keys[4] = {"rbps", "wbps", "riops", "wiops"}; uint64_t values[4] = {d->rbps, d->wbps, d->riops, d->wiops};
        for (unsigned k = 0; k < 4; k++) {
            if (values[k] == NOLIMIT) o->at = kfmt(o->text, o->capacity, o->at, " %s=max", keys[k]);
            else o->at = kfmt(o->text, o->capacity, o->at, " %s=%lu", keys[k], values[k]);
        }
        o->at = kfmt(o->text, o->capacity, o->at, "\n");
    }
}
static void memory_stat_text(struct cgroup* cg, struct out* o) {
    uint64_t anon, file, kernel, shmem;
    if (!cg->parent) {   /* the root: system-wide (reclaim.c meminfo view) */
        uint64_t dirty; file = memory_file_cached_pages(&dirty); shmem = memory_file_shmem_pages();
        struct vm_usage u; vm_usage_total(&u); anon = u.anon;
        uint64_t used = memory_total_pages() - memory_free_pages(), accounted = file + shmem + anon;
        kernel = used > accounted ? used - accounted : 0;
    } else { anon = cg->mem_kind[MEMCG_ANON]; file = cg->mem_kind[MEMCG_FILE]; kernel = cg->mem_kind[MEMCG_KERNEL]; shmem = cg->mem_kind[MEMCG_SHMEM]; }
    /* no LRU lists here: anonymous memory counts as active, page cache (reclaimable) as inactive */
    o->at = kfmt(o->text, o->capacity, o->at,
        "anon %lu\nfile %lu\nkernel %lu\nshmem %lu\nswapcached 0\nactive_anon %lu\ninactive_anon %lu\nactive_file 0\ninactive_file %lu\nunevictable 0\n",
        anon * PAGE, (file + shmem) * PAGE, kernel * PAGE, shmem * PAGE, anon * PAGE, shmem * PAGE, file * PAGE);
    if (cg->parent) o->at = kfmt(o->text, o->capacity, o->at, "swap %lu\n", cg->swap_usage * PAGE);
}
static int file_text(struct cgroup* cg, unsigned f, struct out* o) {
    switch (f) {
    case FL_CONTROLLERS: case FL_SUBTREE: {
        unsigned mask = f == FL_CONTROLLERS ? enabled_controllers(cg) : cg->subtree_control; bool first = true;
        if (f == FL_CONTROLLERS && (cg->type == THREADED || cg->type == DOMAIN_THREADED) && cg->parent) mask &= CT_THREADED | (cg->type == DOMAIN_THREADED ? CT_ALL : 0);
        for (unsigned c = 0; c < CT_COUNT; c++) if (mask & (1u << c)) { o->at = kfmt(o->text, o->capacity, o->at, first ? "%s" : " %s", ctrl_names[c]); first = false; }
        o->at = kfmt(o->text, o->capacity, o->at, "\n"); return 0;
    }
    case FL_PROCS: if (cg->type == THREADED) return -95; procs_text(cg, o, false); return 0;
    case FL_THREADS: procs_text(cg, o, true); return 0;
    case FL_TYPE: o->at = kfmt(o->text, o->capacity, o->at, "%s\n", type_names[cg->type]); return 0;
    case FL_EVENTS:
        o->at = kfmt(o->text, o->capacity, o->at, "populated %u\nfrozen %u\n", cg->nr_populated ? 1u : 0u, subtree_frozen(cg) ? 1u : 0u); return 0;
    case FL_MAX_DEPTH: limit_text(o, cg->max_depth, false); return 0;
    case FL_MAX_DESC: limit_text(o, cg->max_descendants, false); return 0;
    case FL_STAT: o->at = kfmt(o->text, o->capacity, o->at, "nr_descendants %u\nnr_dying_descendants 0\n", cg->nr_descendants); return 0;
    case FL_FREEZE: o->at = kfmt(o->text, o->capacity, o->at, "%u\n", cg->freeze ? 1u : 0u); return 0;
    case FL_CPU_STAT: {
        uint64_t task_cgroup_unaccounted(bool (*inside)(const struct cgroup*, const struct cgroup*), struct cgroup* cg);
        uint64_t usage = cg->parent ? cg->usage_ns + task_cgroup_unaccounted(descendant, cg) : 0;
        if (!cg->parent) { uint64_t busy[MAX_CPUS]; unsigned running, total; task_cpu_usage(busy, &running, &total); for (unsigned i = 0; i < MAX_CPUS; i++) usage += busy[i]; }
        o->at = kfmt(o->text, o->capacity, o->at, "usage_usec %lu\nuser_usec %lu\nsystem_usec 0\n", usage / 1000, usage / 1000);
        if (cg->parent && controller_on(cg, CT_CPU))
            o->at = kfmt(o->text, o->capacity, o->at, "nr_periods %lu\nnr_throttled %lu\nthrottled_usec %lu\nnr_bursts 0\nburst_usec 0\n",
                         cg->nr_periods, cg->nr_throttled, (cg->throttled_ns + (cg->throttled ? native_clock_ns() - cg->throttle_since : 0)) / 1000);
        return 0;
    }
    case FL_CPU_WEIGHT: put_line(o, "%lu\n", cg->weight); return 0;
    case FL_CPU_NICE: {
        static const uint32_t weights[40] = {88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916, 9548, 7620, 6100, 4904, 3906, 3121,
            2501, 1991, 1586, 1277, 1024, 820, 655, 526, 423, 335, 272, 215, 172, 137, 110, 87, 70, 56, 45, 36, 29, 23, 18, 15};
        uint64_t w = (uint64_t)cg->weight * 1024 / 100; int nice = 19;
        for (int i = 0; i < 40; i++) if (weights[i] <= w) { nice = i - 20; if (i && weights[i - 1] - w < w - weights[i]) nice = i - 21; break; }
        o->at = kfmt(o->text, o->capacity, o->at, "%d\n", nice); return 0;
    }
    case FL_CPU_MAX:
        if (cg->quota == NOLIMIT) o->at = kfmt(o->text, o->capacity, o->at, "max %lu\n", cg->period / 1000);
        else o->at = kfmt(o->text, o->capacity, o->at, "%lu %lu\n", cg->quota / 1000, cg->period / 1000);
        return 0;
    case FL_CPU_BURST: put_line(o, "%lu\n", cg->burst / 1000); return 0;
    case FL_CPU_IDLE: put_line(o, "%lu\n", cg->idle ? 1 : 0); return 0;
    case FL_CPUSET_CPUS: o->at = kfmt(o->text, o->capacity, o->at, "%s\n", cg->cpus_text); return 0;
    case FL_CPUSET_MEMS: o->at = kfmt(o->text, o->capacity, o->at, "%s\n", cg->mems_text); return 0;
    case FL_CPUSET_CPUS_EFF: { char t[64]; list_text(cpu_effective(cg), t, sizeof(t)); o->at = kfmt(o->text, o->capacity, o->at, "%s\n", t); return 0; }
    case FL_CPUSET_MEMS_EFF: o->at = kfmt(o->text, o->capacity, o->at, "0\n"); return 0;
    case FL_CPUSET_PARTITION: o->at = kfmt(o->text, o->capacity, o->at, "member\n"); return 0;
    case FL_IO_STAT: io_stat_text(cg, o); return 0;
    case FL_IO_MAX: io_max_text(cg, o); return 0;
    case FL_IO_WEIGHT: put_line(o, "default %lu\n", cg->io_weight); return 0;
    case FL_MEM_CURRENT: put_line(o, "%lu\n", cg->mem_usage * PAGE); return 0;
    case FL_MEM_MIN: limit_text(o, cg->mem_min, true); return 0;
    case FL_MEM_LOW: limit_text(o, cg->mem_low, true); return 0;
    case FL_MEM_HIGH: limit_text(o, cg->mem_high, true); return 0;
    case FL_MEM_MAX: limit_text(o, cg->mem_max, true); return 0;
    case FL_MEM_PEAK: put_line(o, "%lu\n", cg->mem_peak * PAGE); return 0;
    case FL_MEM_EVENTS: case FL_MEM_EVENTS_LOCAL: {
        const uint64_t* e = f == FL_MEM_EVENTS ? cg->mem_events : cg->mem_events_local;
        for (unsigned i = 0; i < EV_COUNT; i++) o->at = kfmt(o->text, o->capacity, o->at, "%s %lu\n", mem_event_names[i], e[i]);
        return 0;
    }
    case FL_MEM_STAT: memory_stat_text(cg, o); return 0;
    case FL_MEM_OOM_GROUP: put_line(o, "%lu\n", cg->oom_group ? 1 : 0); return 0;
    case FL_SWAP_CURRENT: put_line(o, "%lu\n", cg->swap_usage * PAGE); return 0;
    case FL_SWAP_MAX: limit_text(o, cg->swap_max, true); return 0;
    case FL_SWAP_HIGH: limit_text(o, cg->swap_high, true); return 0;
    case FL_SWAP_PEAK: put_line(o, "%lu\n", cg->swap_peak * PAGE); return 0;
    case FL_SWAP_EVENTS: o->at = kfmt(o->text, o->capacity, o->at, "high %lu\nmax %lu\nfail %lu\n", cg->swap_events_high, cg->swap_events_max, cg->swap_events_fail); return 0;
    case FL_PIDS_MAX: limit_text(o, cg->pids_max, false); return 0;
    case FL_PIDS_CURRENT: put_line(o, "%lu\n", cg->pids_current); return 0;
    case FL_PIDS_EVENTS: put_line(o, "max %lu\n", cg->pids_events); return 0;
    case FL_PIDS_EVENTS_LOCAL: put_line(o, "max %lu\n", cg->pids_events_local); return 0;
    case FL_PIDS_PEAK: put_line(o, "%lu\n", cg->pids_peak); return 0;
    }
    return -22;
}
int64_t cgroupfs_read(uint32_t node, uint32_t generation, uint64_t address, uint64_t count, uint64_t offset) {
    struct cgroup* cg = by_node(node, generation); if (!cg) return -19;
    if (cgroupfs_directory(node)) return -21;
    unsigned f = (node & 0xFF) - 1;
    if (!(files[f].mode & 0444)) return -22;
    if (!count) return 0;
    struct out o = {(char*)arena_alloc(OUT_CAPACITY), 0, OUT_CAPACITY}; if (!o.text) return -12;
    o.text[0] = 0;
    int error = file_text(cg, f, &o);
    int64_t result = error;
    if (!error) {
        if (offset >= o.at) result = 0;
        else {
            uint64_t n = o.at - offset; if (n > count) n = count;
            result = !accessible(address, n, true) || copy_to_user((void*)address, o.text + offset, n) ? -14 : (int64_t)n;
        }
    }
    arena_free((uint64_t)o.text, OUT_CAPACITY);
    return result;
}

/* ---- writes ---- */
static int write_subtree(struct cgroup* cg, const char* text) {
    unsigned enable = 0, disable = 0;
    for (const char* p = text;;) {
        p = skip_space(p); while (*p == '\n') p++; p = skip_space(p);
        if (!*p) break;
        char sign = *p++; if (sign != '+' && sign != '-') return -22;
        const char* name = p; while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
        unsigned length = (unsigned)(p - name), c = 0;
        for (; c < CT_COUNT; c++) if (strlen(ctrl_names[c]) == length && !strncmp(ctrl_names[c], name, length)) break;
        if (c == CT_COUNT) return -22;
        if (sign == '+') { enable |= 1u << c; disable &= ~(1u << c); } else { disable |= 1u << c; enable &= ~(1u << c); }
    }
    enable &= ~cg->subtree_control; disable &= cg->subtree_control;
    if (enable & ~enabled_controllers(cg)) return -2;                       /* not in cgroup.controllers */
    if ((cg->type == THREADED) && (enable & ~CT_THREADED)) return -95;
    if (enable && cg->parent && cg->type == DOMAIN && has_processes(cg)) return -16;   /* no internal processes */
    for (struct cgroup* c = cg->children; c; c = c->sibling) if (c->subtree_control & disable) return -16;
    if ((enable & ((1u << CT_CPU) | (1u << CT_CPUSET))) && !cgroup_sched_on) root_cgroup.child_min = task_min_vruntime();   /* the root level's clock starts at the tasks' */
    sched_lock();   /* the throttle and clock state is the scheduler's */
    uint64_t base = sched_group(cg)->child_min;
    for (struct cgroup* c = cg->children; c; c = c->sibling) {   /* children start with the controllers' defaults */
        if (enable & (1u << CT_CPU)) { c->vruntime = c->child_min = base; c->period_start = native_clock_ns(); c->runtime = c->quota == NOLIMIT ? 0 : (int64_t)c->quota; c->throttled = false; }
    }
    for (struct cgroup* c = cg->children; c; c = c->sibling) {
        if (enable & (1u << CT_CPU)) cpu_users++;
        if (disable & (1u << CT_CPU)) { if (c->throttled) { c->throttled = false; } cpu_users--; }
        if (enable & (1u << CT_CPUSET)) cpu_users++;
        if (disable & (1u << CT_CPUSET)) cpu_users--;
        if (enable & (1u << CT_MEMORY)) memory_users++;
        if (disable & (1u << CT_MEMORY)) memory_users--;
    }
    sched_unlock();
    cg->subtree_control = (uint8_t)((cg->subtree_control | enable) & ~disable);
    recount_flags();
    if (disable & (1u << CT_CPU)) task_cgroup_clocks();
    return 0;
}
/* cgroup.procs / cgroup.threads */
static int write_procs(struct cgroup* to, const char* text, bool threads) {
    const char* p = skip_space(text); uint64_t number;
    if (parse_u64(&p, &number) || !line_end(p) || number > 0x7FFFFFFF) return -22;
    struct cgroup* ns_root = current_ns_root();
    uint32_t tid = number ? task_internal_pid((uint32_t)number) : task_tid();
    if (!tid || !task_alive(tid)) return -3;
    uint32_t pid = task_process_id(tid); if (!pid) return -3;
    struct cgroup* from = task_cgroup(tid); if (!from) return -3;
    if (to->removed) return -19;
    /* permissions: the common ancestor's cgroup.procs (the destination's was checked at open) */
    struct cgroup* common = common_ancestor(from, to);
    uint32_t uid, gid; uint16_t mode; file_owner(common, FL_PROCS, &uid, &gid, &mode);
    int e = permission(uid, gid, mode, false, MAY_WRITE); if (e) return e;
    if (!descendant(from, ns_root) || !descendant(to, ns_root)) return -2;  /* nsdelegate */
    if (!threads) {
        if (to->type == THREADED || to->type == DOMAIN_INVALID) return -95;
        if (to->parent && to->subtree_control && to->type == DOMAIN) return -16;
    } else {
        if (domain_of(from) != domain_of(to) || (to->type != THREADED && to != domain_of(to))) return -95;
        if (to->type == DOMAIN && to->parent && to->subtree_control) return -16;
    }
    bool was_frozen = freeze_effective(from);
    if (threads) move_thread(tid, to);
    else for (uint32_t t = task_next_id(pid, 0); t; t = task_next_id(pid, t)) move_thread(t, to);
    if (was_frozen) task_wake_channel(&freeze_channel);   /* parked threads look again (thawed or still frozen) */
    if (freeze_effective(to)) kick_subtree(to);
    return 0;
}
static int write_type(struct cgroup* cg, const char* text) {
    const char* p = skip_space(text);
    if (strncmp(p, "threaded", 8) || !line_end(p + 8)) return -22;
    if (cg->type == THREADED) return 0;
    for (struct cgroup* c = cg->children; c; c = c->sibling) if (c->type != THREADED) return -95;
    if (cg->subtree_control & ~CT_THREADED) return -95;
    struct cgroup* parent = cg->parent;
    if (parent->type == DOMAIN_INVALID) return -95;
    if (parent->type == DOMAIN && parent->parent) {
        if (parent->subtree_control & ~CT_THREADED) return -95;
        parent->type = DOMAIN_THREADED;
    }
    cg->type = THREADED;
    for (struct cgroup* s = parent->children; s; s = s->sibling)   /* domain siblings can no longer hold processes */
        if (s != cg && s->type == DOMAIN && !has_processes(s) && !s->children && parent->type == DOMAIN_THREADED) s->type = DOMAIN_INVALID;
    return 0;
}
static int write_freeze(struct cgroup* cg, const char* text) {
    const char* p = skip_space(text); bool value;
    if ((*p == '0' || *p == '1') && line_end(p + 1)) value = *p == '1'; else return -22;
    if (cg->freeze == value) return 0;
    cg->freeze = value; if (value) freeze_users++; else freeze_users--;
    recount_flags();
    if (value) kick_subtree(cg); else task_wake_channel(&freeze_channel);
    return 0;
}
static void kill_subtree(struct cgroup* cg) {
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid))
        for (uint32_t tid = task_next_id(pid, 0); tid; tid = task_next_id(pid, tid))
            if (descendant(task_cgroup(tid), cg)) { task_signal_process(pid, 9); break; }
}
static int write_cpu_max(struct cgroup* cg, const char* text) {
    const char* p = skip_space(text); uint64_t quota, period = cg->period / 1000;
    if (!strncmp(p, "max", 3)) { quota = NOLIMIT; p += 3; }
    else if (parse_u64(&p, &quota)) return -22;
    p = skip_space(p);
    if (!line_end(p)) { if (parse_u64(&p, &period) || !line_end(p)) return -22; }
    if (period < 1000 || period > 1000000) return -22;                 /* Linux: 1 ms .. 1 s */
    if (quota != NOLIMIT && (quota < 1000 || quota > (1ULL << 44) || quota * 1000 < cg->burst)) return -22;
    sched_lock();   /* cgroup_account runs under it on every CPU: no throttle may land after the limit is lifted */
    cg->quota = quota == NOLIMIT ? NOLIMIT : quota * 1000; cg->period = period * 1000;
    cg->period_start = native_clock_ns(); cg->runtime = quota == NOLIMIT ? 0 : (int64_t)cg->quota;
    if (cg->throttled) { cg->throttled_ns += native_clock_ns() - cg->throttle_since; cg->throttled = false; smp_wake_idle(); }
    sched_unlock();
    return 0;
}
static int write_number(const char* text, uint64_t low, uint64_t high, uint64_t* value) {
    const char* p = skip_space(text); uint64_t v; bool negative = false;
    if (*p == '-') { negative = true; p++; }
    if (parse_u64(&p, &v) || !line_end(p)) return -22;
    if (negative) { if (v > 20) return -34; *value = (uint64_t)(-(int64_t)v); return 0; }
    if (v < low || v > high) return -34;
    *value = v; return 0;
}
static uint16_t tag_of(struct cgroup* cg, unsigned kind) { return (uint16_t)(cg->id | kind << MEMCG_KIND_SHIFT); }
static void memcg_enforce_max(struct cgroup* cg);
static int write_memory(struct cgroup* cg, unsigned f, const char* text) {
    uint64_t v; int e = parse_limit(text, true, &v); if (e) return e;
    bool protected_before = cg->mem_min || cg->mem_low, high_before = cg->mem_high != NOLIMIT;
    switch (f) {
    case FL_MEM_MIN: cg->mem_min = v; break;
    case FL_MEM_LOW: cg->mem_low = v; break;
    case FL_MEM_HIGH: cg->mem_high = v; break;
    case FL_MEM_MAX: cg->mem_max = v; memcg_enforce_max(cg); break;
    case FL_SWAP_MAX: cg->swap_max = v; break;
    case FL_SWAP_HIGH: cg->swap_high = v; break;
    }
    bool protected_after = cg->mem_min || cg->mem_low, high_after = cg->mem_high != NOLIMIT;
    if (protected_after != protected_before) { if (protected_after) protect_users++; else protect_users--; }
    if (high_after != high_before) { if (high_after) high_users++; else high_users--; }
    recount_flags();
    return 0;
}
static int write_io_max(struct cgroup* cg, const char* text) {
    const char* p = skip_space(text); uint64_t major, minor;
    if (parse_u64(&p, &major) || *p++ != ':' || parse_u64(&p, &minor) || major > 4095 || minor > 0xFFFFF) return -22;
    if (!block_device_number_known(major, minor)) return -19;
    uint64_t dev = major << 20 | minor; struct cg_io* d = NULL;
    for (unsigned i = 0; i < IO_DEVICES && !d; i++) if (cg->io[i].dev == dev) d = &cg->io[i];
    for (unsigned i = 0; i < IO_DEVICES && !d; i++) if (!cg->io[i].dev) { d = &cg->io[i]; memset(d, 0, sizeof(*d)); d->dev = dev; d->rbps = d->wbps = d->riops = d->wiops = NOLIMIT; }
    if (!d) return -28;
    uint64_t values[4] = {d->rbps, d->wbps, d->riops, d->wiops};
    for (;;) {
        p = skip_space(p); if (line_end(p)) break;
        const char* keys[4] = {"rbps=", "wbps=", "riops=", "wiops="}; unsigned k = 0;
        for (; k < 4; k++) if (!strncmp(p, keys[k], strlen(keys[k]))) break;
        if (k == 4) return -22;
        p += strlen(keys[k]);
        if (!strncmp(p, "max", 3)) { values[k] = NOLIMIT; p += 3; }
        else if (parse_u64(&p, &values[k]) || !values[k]) return -22;
        if (*p && *p != ' ' && *p != '\n') return -22;
    }
    d->rbps = values[0]; d->wbps = values[1]; d->riops = values[2]; d->wiops = values[3];
    uint64_t now = native_clock_ns(); d->r_at = d->w_at = d->ri_at = d->wi_at = now;
    return 0;
}
static int write_cpuset(struct cgroup* cg, unsigned f, const char* text) {
    uint64_t mask; int e = parse_list(text, &mask); if (e) return e;
    char t[64]; list_text(mask, t, sizeof(t));
    if (f == FL_CPUSET_MEMS) {
        if (mask & ~1ULL) return -22;                 /* one memory node */
        strcpy(cg->mems_text, t); cg->mems = mask; return 0;
    }
    uint64_t all = cpu_count >= 64 ? ~0ULL : (1ULL << cpu_count) - 1;
    if (mask & ~all) return -22;
    if (mask && cg->parent && cg->parent->parent && controller_on(cg->parent, CT_CPUSET) && cg->parent->cpus && (mask & ~cg->parent->cpus)) return -22;
    strcpy(cg->cpus_text, t); cg->cpus = mask;
    kick_subtree(cg);   /* tasks on CPUs outside the new set leave them */
    return 0;
}
int64_t cgroupfs_write(uint32_t node, uint32_t generation, uint64_t address, uint64_t count) {
    struct cgroup* cg = by_node(node, generation); if (!cg) return -19;
    if (cgroupfs_directory(node)) return -21;
    unsigned f = (node & 0xFF) - 1;
    if (!(files[f].mode & 0222)) return -13;
    if (!count) return 0;
    if (count >= 4096) return -22;
    char text[4096];
    if (!accessible(address, count, false) || copy_from_user(text, (const void*)address, count)) return -14;
    text[count] = 0;
    for (uint64_t i = 0; i < count; i++) if (!text[i]) { text[i] = 0; break; }
    /* nsdelegate: a namespace root's files other than procs/threads/subtree_control are not written from inside */
    struct cgroup* ns_root = current_ns_root();
    if (ns_root != &root_cgroup && cg == ns_root && !(files[f].flags & F_DELEGATE)) return -1;
    int e = 0; uint64_t v;
    switch (f) {
    case FL_SUBTREE: e = write_subtree(cg, text); break;
    case FL_PROCS: e = write_procs(cg, text, false); break;
    case FL_THREADS: e = write_procs(cg, text, true); break;
    case FL_TYPE: e = write_type(cg, text); break;
    case FL_MAX_DEPTH: e = parse_limit(text, false, &v); if (!e) cg->max_depth = v; break;
    case FL_MAX_DESC: e = parse_limit(text, false, &v); if (!e) cg->max_descendants = v; break;
    case FL_FREEZE: e = write_freeze(cg, text); break;
    case FL_KILL: { const char* p = skip_space(text); if (*p != '1' || !line_end(p + 1)) { e = -22; break; } kill_subtree(cg); break; }
    case FL_CPU_WEIGHT: { const char* p = skip_space(text); if (parse_u64(&p, &v) || !line_end(p)) { e = -22; break; } if (v < 1 || v > 10000) { e = -34; break; } cg->weight = (uint32_t)v; break; }
    case FL_CPU_NICE: {
        const char* p = skip_space(text); bool negative = *p == '-'; if (negative) p++;
        uint64_t n; if (parse_u64(&p, &n) || !line_end(p) || (negative ? n > 20 : n > 19)) { e = negative || n > 19 ? -34 : -22; break; }
        static const uint32_t weights[40] = {88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916, 9548, 7620, 6100, 4904, 3906, 3121,
            2501, 1991, 1586, 1277, 1024, 820, 655, 526, 423, 335, 272, 215, 172, 137, 110, 87, 70, 56, 45, 36, 29, 23, 18, 15};
        int nice = negative ? -(int)n : (int)n; uint64_t w = (uint64_t)weights[nice + 20] * 100 / 1024;
        cg->weight = w < 1 ? 1 : w > 10000 ? 10000 : (uint32_t)w; break;
    }
    case FL_CPU_MAX: e = write_cpu_max(cg, text); break;
    case FL_CPU_BURST: e = write_number(text, 0, 1000000, &v); if (!e) { if (cg->quota != NOLIMIT && v * 1000 > cg->quota) e = -22; else cg->burst = v * 1000; } break;
    case FL_CPU_IDLE: { const char* p = skip_space(text); if ((*p != '0' && *p != '1') || !line_end(p + 1)) { e = -22; break; } cg->idle = *p == '1'; break; }
    case FL_CPUSET_CPUS: case FL_CPUSET_MEMS: e = write_cpuset(cg, f, text); break;
    case FL_CPUSET_PARTITION: { const char* p = skip_space(text); if (strncmp(p, "member", 6) || !line_end(p + 6)) e = -22; break; }   /* partitions: not supported */
    case FL_IO_MAX: e = write_io_max(cg, text); break;
    case FL_IO_WEIGHT: {
        const char* p = skip_space(text); if (!strncmp(p, "default", 7)) p = skip_space(p + 7);
        if (parse_u64(&p, &v) || !line_end(p)) { e = -22; break; }
        if (v < 1 || v > 10000) { e = -34; break; }
        cg->io_weight = (uint32_t)v; break;
    }
    case FL_MEM_MIN: case FL_MEM_LOW: case FL_MEM_HIGH: case FL_MEM_MAX: case FL_SWAP_MAX: case FL_SWAP_HIGH: e = write_memory(cg, f, text); break;
    case FL_MEM_PEAK: cg->mem_peak = cg->mem_usage; break;   /* any write resets */
    case FL_SWAP_PEAK: cg->swap_peak = cg->swap_usage; break;
    case FL_MEM_OOM_GROUP: { const char* p = skip_space(text); if ((*p != '0' && *p != '1') || !line_end(p + 1)) { e = -22; break; } cg->oom_group = *p == '1'; break; }
    case FL_MEM_RECLAIM: {
        const char* p = skip_space(text); uint64_t bytes; e = parse_u64(&p, &bytes); if (e) { e = -22; break; }
        unsigned shift = 0; if (*p == 'K' || *p == 'k') shift = 10; else if (*p == 'M' || *p == 'm') shift = 20; else if (*p == 'G' || *p == 'g') shift = 30;
        if (shift) { p++; if (bytes > (NOLIMIT >> shift)) { e = -34; break; } bytes <<= shift; }
        p = skip_space(p);
        if (!strncmp(p, "swappiness=", 11)) { p += 11; uint64_t s; if (parse_u64(&p, &s) || s > 200) { e = -22; break; } }
        if (!line_end(p)) { e = -22; break; }
        uint64_t want = (bytes + PAGE - 1) / PAGE, before = cg->mem_usage;
        struct cgroup* saved = memcg_scope; memcg_scope = cg;
        for (unsigned priority = 0; priority <= 12 && before - (cg->mem_usage < before ? cg->mem_usage : before) < want; priority++)
            reclaim_cgroup_shrink((unsigned)(want > 4096 ? 4096 : want), priority);
        memcg_scope = saved;
        if (before - (cg->mem_usage < before ? cg->mem_usage : before) < want) e = -11;
        break;
    }
    case FL_PIDS_MAX: e = parse_limit(text, false, &v); if (!e) { if (v != NOLIMIT && v > 0x7FFFFFFF) e = -22; else cg->pids_max = v; } break;
    default: e = -22;
    }
    return e ? e : (int64_t)count;
}

/* ---- mkdir / rmdir / chown / chmod (kernel.c) ---- */
static struct cgroup* resolve_parent(const char* path, const char** leaf) {
    if (!cgroupfs_path(path)) return NULL;
    char parent[1024]; unsigned n = strlen(path); if (n >= sizeof(parent)) return NULL;
    strcpy(parent, path);
    while (n > 14 && parent[n - 1] == '/') parent[--n] = 0;
    char* slash = parent + n; while (slash > parent && *slash != '/') slash--;
    if (slash <= parent + 13) return NULL;   /* the root itself */
    *slash = 0; *leaf = path + (slash - parent) + 1;
    uint32_t node, generation;
    if (cgroupfs_resolve(parent, &node, &generation) || !cgroupfs_directory(node)) return NULL;
    return by_node(node, generation);
}
static int find_cgroup(const char* path, struct cgroup** out, unsigned* file) {
    uint32_t node, generation; int e = cgroupfs_resolve(path, &node, &generation); if (e) return e;
    *out = by_node(node, generation); if (!*out) return -2;
    *file = node & 0xFF; return 0;
}
bool memcg_id_busy(uint32_t id);
static bool block_device_number_known(uint64_t major, uint64_t minor) {   /* io.max: whole disks only (Linux) */
    for (unsigned i = 0; i < block_device_count(); i++) {
        struct block_device* dev = block_device_get(i);
        if (dev && !dev->removed && dev->major == major && dev->minor == minor) return true;
    }
    return false;
}
static uint32_t allocate_id(void) {
    static uint32_t cursor = 1;
    for (uint32_t i = 0; i < CG_MAX - 1; i++) {
        uint32_t id = 1 + (cursor + i - 1) % (CG_MAX - 1);
        if (!table[id] && !memcg_id_busy(id)) { cursor = id + 1; return id; }
    }
    return 0;
}
int cgroupfs_mkdir(const char* path, uint32_t mode) {
    const char* leaf = NULL; struct cgroup* parent = resolve_parent(path, &leaf);
    if (!parent) { uint32_t node, g; return cgroupfs_resolve(path, &node, &g) ? -2 : -17; }
    unsigned length = 0; while (leaf[length] && leaf[length] != '/') length++;
    if (!length || length > 255) return length ? -36 : -17;
    if (child_named(parent, leaf, length)) return -17;
    for (unsigned f = 0; f < FL_COUNT; f++) if (file_visible(parent, f) && strlen(files[f].name) == length && !strncmp(files[f].name, leaf, length)) return -17;
    if ((length == 1 && leaf[0] == '.') || (length == 2 && leaf[0] == '.' && leaf[1] == '.')) return -17;
    for (unsigned i = 0; i < length; i++) if (leaf[i] == '\n') return -22;
    int e = permission(parent->uid, parent->gid, parent->mode, true, MAY_WRITE | MAY_EXEC); if (e) return e;
    for (struct cgroup* g = parent; g; g = g->parent) {
        if (g->max_depth != NOLIMIT && parent->depth + 1 - g->depth > g->max_depth) return -11;
        if (g->max_descendants != NOLIMIT && g->nr_descendants + 1 > g->max_descendants) return -11;
    }
    if (parent->type == DOMAIN_INVALID) return -95;
    uint32_t id = allocate_id(); if (!id) return -28;
    struct cgroup* cg = kslab_alloc(&cgroup_slab); if (!cg) return -12;
    memset(cg, 0, sizeof(*cg));
    cg->parent = parent; cg->id = id; cg->generation = generations[id]; cg->depth = parent->depth + 1;
    memcpy(cg->name, leaf, length); cg->name[length] = 0;
    struct credentials* c = credentials_current();
    cg->uid = cg->file_uid = credentials_kernel_id(c, false, 3); cg->gid = cg->file_gid = credentials_kernel_id(c, true, 3);
    cg->mode = (uint16_t)(mode & 07777);
    /* a domain below a threaded cgroup or below a non-root thread root is invalid until made threaded */
    cg->type = parent->type == THREADED || (parent->type == DOMAIN_THREADED && parent->parent) ? DOMAIN_INVALID : DOMAIN;
    cg->max_depth = cg->max_descendants = NOLIMIT; cg->pids_max = NOLIMIT;
    cg->weight = 100; cg->quota = NOLIMIT; cg->period = 100000000ULL; cg->period_start = native_clock_ns();
    cg->vruntime = cg->child_min = sched_group(parent)->child_min;
    cg->mem_min = cg->mem_low = 0; cg->mem_high = cg->mem_max = cg->swap_max = cg->swap_high = NOLIMIT;
    cg->io_weight = 100;
    cg->references = 1;   /* the tree */
    get_cgroup(parent);
    cg->sibling = parent->children; parent->children = cg;
    table[id] = cg; live_cgroups++;
    for (struct cgroup* g = parent; g; g = g->parent) g->nr_descendants++;
    if (parent->subtree_control & (1u << CT_CPU)) cpu_users++;
    if (parent->subtree_control & (1u << CT_CPUSET)) cpu_users++;
    if (parent->subtree_control & (1u << CT_MEMORY)) memory_users++;
    recount_flags();
    return 0;
}
static void memcg_reparent(struct cgroup* cg);
int cgroupfs_rmdir(const char* path) {
    struct cgroup* cg; unsigned file; int e = find_cgroup(path, &cg, &file); if (e) return e;
    if (file) return -20;
    if (cg == &root_cgroup) return -16;
    struct cgroup* parent = cg->parent;
    e = permission(parent->uid, parent->gid, parent->mode, true, MAY_WRITE | MAY_EXEC); if (e) return e;
    if (cg->nr_populated || cg->children) return -16;
    for (struct cgroup** link = &parent->children; *link; link = &(*link)->sibling) if (*link == cg) { *link = cg->sibling; break; }
    cg->removed = true; live_cgroups--;
    { void bpf_cgroup_release(void** slot); if (cg->bpf) bpf_cgroup_release(&cg->bpf); }
    for (struct cgroup* g = parent; g; g = g->parent) g->nr_descendants--;
    if (cg->freeze) freeze_users--;
    if (cg->mem_high != NOLIMIT) high_users--;
    if (cg->mem_min || cg->mem_low) protect_users--;
    if (controller_on(cg, CT_CPU)) cpu_users--;
    if (controller_on(cg, CT_CPUSET)) cpu_users--;
    if (controller_on(cg, CT_MEMORY)) memory_users--;
    memcg_reparent(cg);
    recount_flags();
    put_cgroup(cg);   /* the tree's reference; zombies and namespaces may keep it a little longer */
    return 0;
}
int cgroupfs_chown(const char* path, uint32_t uid, uint32_t gid) {
    struct cgroup* cg; unsigned file; int e = find_cgroup(path, &cg, &file); if (e) return e;
    uint32_t ouid, ogid; uint16_t mode;
    if (file) file_owner(cg, file - 1, &ouid, &ogid, &mode); else { ouid = cg->uid; ogid = cg->gid; mode = cg->mode; }
    struct credentials* c = credentials_current(); uint32_t fsuid = credentials_kernel_id(c, false, 3);
    if (uid != ~0U && uid != ouid && !capable_wrt(CAP_CHOWN, ouid, ogid)) return -1;
    if (gid != ~0U && gid != ogid && !capable_wrt(CAP_CHOWN, ouid, ogid) && (fsuid != ouid || !credentials_in_group(c, gid, false))) return -1;
    if (uid == ~0U) uid = ouid;
    if (gid == ~0U) gid = ogid;
    if (!file) { cg->uid = uid; cg->gid = gid; return 0; }
    struct cg_owner* o = owner_slot(cg, file - 1); if (!o) return -28;
    o->uid = uid; o->gid = gid; return 0;
}
int cgroupfs_chmod(const char* path, uint32_t mode) {
    struct cgroup* cg; unsigned file; int e = find_cgroup(path, &cg, &file); if (e) return e;
    uint32_t ouid, ogid; uint16_t old;
    if (file) file_owner(cg, file - 1, &ouid, &ogid, &old); else { ouid = cg->uid; ogid = cg->gid; old = cg->mode; }
    if (credentials_kernel_id(credentials_current(), false, 3) != ouid && !capable_wrt(CAP_FOWNER, ouid, ogid)) return -1;
    if (!file) { cg->mode = (uint16_t)(mode & 07777); return 0; }
    struct cg_owner* o = owner_slot(cg, file - 1); if (!o) return -28;
    o->mode = (uint16_t)(mode & 0777); return 0;
}
struct cgroup* cgroupfs_directory_of(uint32_t node, uint32_t generation) {
    struct cgroup* cg = by_node(node, generation); return cg && cgroupfs_directory(node) ? cg : NULL;
}
/* CLONE_INTO_CGROUP: as a cgroup.procs write of the new process (the caller's write access to the destination's
 * cgroup.procs and to the common ancestor's, nsdelegate, no internal processes, a valid domain). */
int cgroup_attach_check(struct cgroup* to) {
    if (!to || to->removed) return -19;
    uint32_t uid, gid; uint16_t mode; file_owner(to, FL_PROCS, &uid, &gid, &mode);
    int e = permission(uid, gid, mode, false, MAY_WRITE); if (e) return e;
    struct cgroup* from = task_cgroup_running(); if (!from) from = &root_cgroup;
    file_owner(common_ancestor(from, to), FL_PROCS, &uid, &gid, &mode);
    if ((e = permission(uid, gid, mode, false, MAY_WRITE))) return e;
    struct cgroup* ns_root = current_ns_root();
    if (!descendant(from, ns_root) || !descendant(to, ns_root)) return -2;
    if (to->type == THREADED || to->type == DOMAIN_INVALID) return -95;
    if (to->parent && to->subtree_control) return -16;
    return 0;
}

/* ---- /proc/PID/cgroup, /proc/cgroups ---- */
int cgroup_proc_text(uint32_t tid, char* out, unsigned capacity) {
    struct cgroup* cg = task_cgroup(tid); if (!cg) return -3;
    char path[1024]; path_of(cg, current_ns_root(), path, sizeof(path));
    return (int)kfmt(out, capacity, 0, "0::%s\n", path);
}
int cgroup_ns_root_path(char* out, unsigned capacity) {   /* mount.c: a cgroup2 mount shows the mounter's namespace root */
    unsigned n = path_of(current_ns_root(), &root_cgroup, out, capacity);
    return n + 1 >= capacity ? -36 : (int)n;
}
int cgroup_proc_cgroups(char* out, unsigned capacity) {
    unsigned n = kfmt(out, capacity, 0, "#subsys_name\thierarchy\tnum_cgroups\tenabled\n");
    for (unsigned c = 0; c < CT_COUNT; c++) n = kfmt(out, capacity, n, "%s\t0\t%u\t1\n", ctrl_names[c], live_cgroups);
    return (int)n;
}

/* ---- cpu: accounting, group pick, bandwidth ---- */
static uint64_t group_weight(const struct cgroup* cg) { return cg->idle ? 3 : (uint64_t)cg->weight * 1024 / 100; }
/* Each period adds the quota (Linux __refill_cfs_bandwidth_runtime): what was left counts up to cpu.max.burst, and a group that ran past its quota,
 * because the tick that should have stopped it came late, stays throttled until the new quotas have paid for that. */
static void new_period(struct cgroup* cg, uint64_t now) {
    if (now < cg->period_start + cg->period) return;
    uint64_t periods = (now - cg->period_start) / cg->period; int64_t most = (int64_t)(cg->quota + cg->burst);
    cg->period_start += periods * cg->period;
    if (cg->period_active) cg->nr_periods++;
    cg->period_active = false;
    cg->runtime = cg->runtime >= most || periods > (uint64_t)(most - cg->runtime) / cg->quota ? most : cg->runtime + (int64_t)(periods * cg->quota);
    if (cg->throttled && cg->runtime > 0) { cg->throttled = false; cg->throttled_ns += now - cg->throttle_since; }
}
uint64_t cgroup_account(struct cgroup* cg, uint64_t ns, uint64_t weight) {
    (void)weight;
    if (!cg) return 0;
    uint64_t now = 0, deadline = 0;
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) {
        g->usage_ns += ns;
        if (!cgroup_sched_on || !controller_on(g, CT_CPU)) continue;
        g->vruntime += ns * 1024 / group_weight(g);
        if (g->quota == NOLIMIT) continue;
        if (!now) now = native_clock_ns();
        new_period(g, now);
        g->period_active = true; g->runtime -= (int64_t)ns;
        if (!g->throttled && g->runtime <= 0) {
            g->throttled = true; g->nr_throttled++; g->throttle_since = now;
            if (!deadline || g->period_start + g->period < deadline) deadline = g->period_start + g->period;
        }
    }
    return deadline;   /* the caller arms it after sched_unlock (task_timer_deadline takes sched_lock) */
}
bool cgroup_sched_throttled(struct cgroup* cg, uint64_t ran) {
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) {
        if (!controller_on(g, CT_CPU) || g->quota == NOLIMIT) continue;
        if (g->throttled) return true;
        uint64_t now = native_clock_ns();
        if (now >= g->period_start + g->period) continue;   /* a new period: the quota is back */
        if (g->runtime <= (int64_t)ran) return true;
    }
    return false;
}
void cgroup_cpu_expire(uint64_t now) {
    if (!cgroup_sched_on) return;
    bool woke = false; uint64_t next = 0;
    sched_lock();   /* the same lock as cgroup_account and the cpu.max writer */
    for (unsigned id = 1; id < CG_MAX; id++) {
        struct cgroup* g = table[id];
        if (!g || g->removed || g->quota == NOLIMIT || !controller_on(g, CT_CPU)) continue;
        if (!g->throttled) continue;
        new_period(g, now); if (!g->throttled) { woke = true; continue; }
        if (!next || g->period_start + g->period < next) next = g->period_start + g->period;
    }
    if (woke) smp_wake_idle();
    sched_unlock();
    if (next) task_timer_deadline(next);
}
static bool cpu_allowed(struct cgroup* cg) {
    for (struct cgroup* g = cg; g && g->parent; g = g->parent)
        if (controller_on(g, CT_CPUSET) && g->cpus) return (cpu_effective(cg) >> cpu_self()->index) & 1;
    return true;
}
struct cgroup* cgroup_sched_child(struct cgroup* task_cg, struct cgroup* level) {
    struct cgroup* cg = task_cg ? task_cg : &root_cgroup;
    if (!cpu_allowed(cg)) return CGROUP_SKIP;
    struct cgroup* g = sched_group(cg);      /* the task's own scheduling entity group */
    if (g == level) return NULL;
    for (;;) {                               /* up the chain of scheduling groups until the one directly below level */
        if (g->throttled) return CGROUP_SKIP;
        struct cgroup* up = g->parent ? sched_group(g->parent) : NULL;
        if (!up) return CGROUP_SKIP;         /* not below level */
        if (up == level) return g;
        g = up;
    }
}
uint64_t cgroup_sched_vruntime(struct cgroup* cg) { return cg->vruntime; }
#define WAKE_CREDIT_NS 3000000ULL
/* Each scheduling level keeps its own virtual clock (child_min: the latest virtual time picked there, a task's or a
 * group's), as CFS keeps one per cfs_rq: a group that was idle rejoins near that clock, never with an unbounded
 * backlog of credit, and a task waking in a group is placed by its group's clock (cgroup_sched_floor). */
void cgroup_sched_picked(struct cgroup* cg, struct cgroup* level, uint64_t vruntime) {
    if (cg) {
        uint64_t floor = level->child_min;
        if (floor > WAKE_CREDIT_NS && cg->vruntime + WAKE_CREDIT_NS < floor) cg->vruntime = floor - WAKE_CREDIT_NS;
        vruntime = cg->vruntime;
    }
    if (vruntime > level->child_min) level->child_min = vruntime;
}
uint64_t cgroup_sched_floor(struct cgroup* task_cg) { return sched_group(task_cg ? task_cg : &root_cgroup)->child_min; }

/* ---- memory controller ---- */
struct cgroup* volatile memcg_scope;
static volatile int memcg_lock;
static uint32_t id_charges[CG_MAX];          /* frames + swap slots still tagged with an id (blocks its reuse) */
static struct cgroup* id_owner[CG_MAX];      /* the cgroup an id charges (its nearest live ancestor after removal) */
static struct cgroup* failed[MAX_CPUS];      /* the cgroup whose memory.max refused this CPU's last user page */
static void* failed_task[MAX_CPUS];          /* ... and the task it was refused to (a stale mark is ignored) */
bool memcg_id_busy(uint32_t id) { return id < CG_MAX && id_charges[id]; }
static struct cgroup* tag_owner(uint16_t tag) {
    uint32_t id = tag & ((1u << MEMCG_ID_BITS) - 1);
    return id && id < CG_MAX ? id_owner[id] : NULL;
}
static void charge_chain(struct cgroup* cg, int64_t pages, unsigned kind) {
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) {
        g->mem_usage += (uint64_t)pages; g->mem_kind[kind] += (uint64_t)pages;
        if (g->mem_usage > g->mem_peak) g->mem_peak = g->mem_usage;
    }
}
uint16_t memcg_charge_frames(uint64_t pages, bool user) {
    struct cgroup* running = task_cgroup_running();
    struct cgroup* cg = running ? memcg_of(running) : NULL;
    if (!cg) return 0;
    spin_acquire(&memcg_lock);
    if (user) {
        for (struct cgroup* g = cg; g && g->parent; g = g->parent)
            if (g->mem_max != NOLIMIT && g->mem_usage + pages > g->mem_max) {
                g->mem_events_local[EV_MAX]++;
                for (struct cgroup* h = g; h && h->parent; h = h->parent) h->mem_events[EV_MAX]++;
                failed[cpu_self()->index % MAX_CPUS] = g; failed_task[cpu_self()->index % MAX_CPUS] = cpu_self()->task;
                spin_release(&memcg_lock);
                return MEMCG_REFUSED;
            }
    }
    unsigned kind = user ? MEMCG_ANON : MEMCG_KERNEL;
    id_owner[cg->id] = cg; id_charges[cg->id] += (uint32_t)pages;
    charge_chain(cg, (int64_t)pages, kind);
    bool high = false;
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) if (g->mem_high != NOLIMIT && g->mem_usage > g->mem_high) high = true;
    spin_release(&memcg_lock);
    if (high) cgroup_return_work = true;
    return tag_of(cg, kind);
}
void memcg_uncharge(uint16_t tag, uint64_t pages) {
    if (!tag || tag == MEMCG_REFUSED) return;
    spin_acquire(&memcg_lock);
    uint32_t id = tag & ((1u << MEMCG_ID_BITS) - 1);
    struct cgroup* cg = tag_owner(tag);
    if (cg) charge_chain(cg, -(int64_t)pages, tag >> MEMCG_KIND_SHIFT);
    if (id < CG_MAX && id_charges[id] >= pages) id_charges[id] -= (uint32_t)pages; else if (id < CG_MAX) id_charges[id] = 0;
    if (id < CG_MAX && !id_charges[id] && (!table[id] || table[id]->removed)) id_owner[id] = NULL;
    spin_release(&memcg_lock);
}
uint16_t memcg_set_kind(uint16_t tag, unsigned kind) {
    if (!tag || tag == MEMCG_REFUSED) return tag;
    unsigned old = tag >> MEMCG_KIND_SHIFT; if (old == kind) return tag;
    spin_acquire(&memcg_lock);
    struct cgroup* cg = tag_owner(tag);
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) { g->mem_kind[old]--; g->mem_kind[kind]++; }
    spin_release(&memcg_lock);
    return (uint16_t)((tag & ((1u << MEMCG_ID_BITS) - 1)) | kind << MEMCG_KIND_SHIFT);
}
/* A removed cgroup's remaining charges (page cache, swap) move to its parent; frames keep their tag, which now names
 * the parent until they are freed. */
static void memcg_reparent(struct cgroup* cg) {
    spin_acquire(&memcg_lock);
    struct cgroup* parent = cg->parent;
    for (uint32_t id = 1; id < CG_MAX; id++) if (id_owner[id] == cg) id_owner[id] = parent;
    if (parent && parent->parent) {   /* the hierarchical counters of the ancestors already include it */ }
    spin_release(&memcg_lock);
}
bool memcg_swap_charge(uint16_t tag) {
    struct cgroup* cg; bool ok = true;
    spin_acquire(&memcg_lock);
    cg = tag_owner(tag);
    for (struct cgroup* g = cg; g && g->parent; g = g->parent)
        if (g->swap_max != NOLIMIT && g->swap_usage + 1 > g->swap_max) { ok = false; g->swap_events_max++; g->swap_events_fail++; break; }
    if (ok && cg) {
        uint32_t id = tag & ((1u << MEMCG_ID_BITS) - 1); id_charges[id]++;
        for (struct cgroup* g = cg; g && g->parent; g = g->parent) {
            g->swap_usage++; if (g->swap_usage > g->swap_peak) g->swap_peak = g->swap_usage;
            if (g->swap_high != NOLIMIT && g->swap_usage > g->swap_high) g->swap_events_high++;
        }
    }
    spin_release(&memcg_lock);
    return ok;
}
void memcg_swap_uncharge(uint16_t tag) {
    if (!tag) return;
    spin_acquire(&memcg_lock);
    struct cgroup* cg = tag_owner(tag); uint32_t id = tag & ((1u << MEMCG_ID_BITS) - 1);
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) if (g->swap_usage) g->swap_usage--;
    if (id < CG_MAX && id_charges[id]) id_charges[id]--;
    if (id < CG_MAX && !id_charges[id] && (!table[id] || table[id]->removed)) id_owner[id] = NULL;
    spin_release(&memcg_lock);
}
bool memcg_failed_pending(void) {
    unsigned index = cpu_self()->index % MAX_CPUS;
    if (failed[index] && failed_task[index] != cpu_self()->task) failed[index] = NULL;   /* another task's stale mark */
    return failed[index] != NULL;
}
bool memcg_tag_in_scope(uint16_t tag) {
    struct cgroup* scope = memcg_scope; if (!scope) return true;
    return descendant(tag_owner(tag), scope);
}
/* spaces of the scoped reclaim: those a task of the scope's subtree runs in (rebuilt per scoped round) */
#define SCOPE_SPACES 256
static struct address_space* scope_spaces[SCOPE_SPACES]; static unsigned scope_space_count; static bool scope_overflow;
static void scope_collect(struct cgroup* scope) {
    scope_space_count = 0; scope_overflow = false;
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid)) {
        uint32_t tid = task_next_id(pid, 0); if (!tid) continue;
        if (!descendant(task_cgroup(tid), scope)) continue;
        struct address_space* s = task_space(tid); if (!s) continue;
        bool known = false; for (unsigned i = 0; i < scope_space_count; i++) if (scope_spaces[i] == s) known = true;
        if (known) continue;
        if (scope_space_count == SCOPE_SPACES) { scope_overflow = true; continue; }
        scope_spaces[scope_space_count++] = s;
    }
}
bool memcg_space_in_scope(struct address_space* space) {
    if (!memcg_scope) return true;
    for (unsigned i = 0; i < scope_space_count; i++) if (scope_spaces[i] == space) return true;
    return scope_overflow;
}
bool memcg_oom_candidate(uint32_t pid) {
    if (!memcg_scope) return true;
    uint32_t tid = task_next_id(pid, 0);
    return tid && descendant(task_cgroup(tid), memcg_scope);
}
static bool over_max(struct cgroup* cg, unsigned pages) {
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) if (g->mem_max != NOLIMIT && g->mem_usage + pages > g->mem_max) return true;
    return false;
}
/* The group whose limit refused the page: reclaim it alone, then its own OOM killer (memory.oom.group: the whole
 * group). True when the access should be retried. */
static void oom_group_kill(struct cgroup* cg) {
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid)) {
        uint32_t tid = task_next_id(pid, 0);
        if (tid && descendant(task_cgroup(tid), cg)) { struct task_info info; if (task_info(pid, false, &info) && info.oom_score_adj != -1000) task_oom_kill(pid); }
    }
}
int reclaim_cgroup_oom(unsigned pages);   /* reclaim.c: oom_kill inside memcg_scope: 1 killed, 0 nothing killable */
static int memcg_oom(struct cgroup* cg, unsigned pages) {
    struct cgroup* saved = memcg_scope; memcg_scope = cg; scope_collect(cg);
    int result = reclaim_cgroup_oom(pages);   /* reclaim.c oom_kill in the scope: 1 killed, 0 nothing killable */
    memcg_scope = saved;
    if (result > 0) {
        cg->mem_events_local[EV_OOM]++; cg->mem_events_local[EV_OOM_KILL]++;
        for (struct cgroup* g = cg; g && g->parent; g = g->parent) { g->mem_events[EV_OOM]++; g->mem_events[EV_OOM_KILL]++; }
        struct cgroup* group = NULL;
        for (struct cgroup* g = cg; g && g->parent; g = g->parent) if (g->oom_group) group = g;
        if (group) { oom_group_kill(group); group->mem_events_local[EV_OOM_GROUP_KILL]++; for (struct cgroup* g = group; g && g->parent; g = g->parent) g->mem_events[EV_OOM_GROUP_KILL]++; }
    }
    return result;
}
bool memcg_reclaim_direct(unsigned pages, bool may_oom) {
    unsigned index = cpu_self()->index % MAX_CPUS;
    struct cgroup* cg = failed[index]; failed[index] = NULL;
    if (!cg || cg->removed) return true;
    if (task_exiting()) return true;
    struct cgroup* saved = memcg_scope; memcg_scope = cg;
    for (unsigned priority = 0; priority <= 12; priority++) {
        if (!over_max(cg, pages)) break;
        scope_collect(cg);
        reclaim_cgroup_shrink(32 + pages, priority);
    }
    memcg_scope = saved;
    if (!over_max(cg, pages)) return true;
    if (!may_oom) return false;
    int killed = memcg_oom(cg, pages);
    if (killed > 0) return true;
    /* nothing in the group could be killed (all oom_score_adj -1000): the task that needs the page ends instead of
     * looping on a refused fault */
    task_oom_kill(task_pid());
    return true;
}
static void memcg_enforce_max(struct cgroup* cg) {
    struct cgroup* saved = memcg_scope; memcg_scope = cg;
    for (unsigned round = 0; round < 16 && cg->mem_max != NOLIMIT && cg->mem_usage > cg->mem_max; round++) {
        scope_collect(cg);
        if (!reclaim_cgroup_shrink((unsigned)(cg->mem_usage - cg->mem_max > 4096 ? 4096 : cg->mem_usage - cg->mem_max), round < 12 ? round : 12) && round >= 12) {
            if (memcg_oom(cg, 0) <= 0) break;
        }
    }
    memcg_scope = saved;
}
static bool memcg_high_work(struct cgroup* running) {
    struct cgroup* cg = memcg_of(running); if (!cg) return false;
    struct cgroup* over = NULL;
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) if (g->mem_high != NOLIMIT && g->mem_usage > g->mem_high) over = g;
    if (!over) return false;
    over->mem_events_local[EV_HIGH]++;
    for (struct cgroup* g = over; g && g->parent; g = g->parent) g->mem_events[EV_HIGH]++;
    struct cgroup* saved = memcg_scope; memcg_scope = over;
    for (unsigned priority = 0; priority <= 12 && over->mem_usage > over->mem_high; priority++) {
        scope_collect(over);
        reclaim_cgroup_shrink((unsigned)(over->mem_usage - over->mem_high > 1024 ? 1024 : over->mem_usage - over->mem_high), priority);
    }
    memcg_scope = saved;
    if (over->mem_usage > over->mem_high) {   /* still above: throttle (Linux mem_cgroup_handle_over_high), at most 2 s */
        int channel; uint64_t excess = over->mem_usage - over->mem_high, delay = excess * 1000000ULL;
        if (delay > 2000000000ULL) delay = 2000000000ULL;
        task_wait_until(&channel, native_clock_ns() + delay);
    }
    return true;
}
/* memory.min/low: global reclaim skips address spaces whose group is inside its protection (min always, low unless
 * reclaim found nothing else: priority >= 10) */
bool memcg_space_protected(struct address_space* space, unsigned priority) {
    if (!memcg_on || !protect_users || memcg_scope) return false;
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid)) {
        uint32_t tid = task_next_id(pid, 0); if (!tid || task_space(tid) != space) continue;
        struct cgroup* cg = memcg_of(task_cgroup(tid));
        for (struct cgroup* g = cg; g && g->parent; g = g->parent) {
            if (g->mem_min && g->mem_usage <= g->mem_min) return true;
            if (g->mem_low && g->mem_usage <= g->mem_low && priority < 10) {
                if (priority + 1 == 10) { g->mem_events_local[EV_LOW]++; for (struct cgroup* h = g; h && h->parent; h = h->parent) h->mem_events[EV_LOW]++; }
                return true;
            }
        }
        return false;
    }
    return false;
}

/* ---- io controller (blockdev.c) ---- */
static struct cg_io* io_slot(struct cgroup* cg, uint64_t dev, bool create) {
    for (unsigned i = 0; i < IO_DEVICES; i++) if (cg->io[i].dev == dev) return &cg->io[i];
    if (!create) return NULL;
    for (unsigned i = 0; i < IO_DEVICES; i++) if (!cg->io[i].dev) {
        struct cg_io* d = &cg->io[i]; memset(d, 0, sizeof(*d)); d->dev = dev; d->rbps = d->wbps = d->riops = d->wiops = NOLIMIT; return d;
    }
    return NULL;
}
/* A request of `bytes` to device major:minor by the running task: accounted to its cgroup and ancestors; returns the
 * delay (ns) io.max imposes on the caller (0: go now). Token buckets refill continuously at the limit rate and hold
 * at most one second of budget. */
static uint64_t bucket(uint64_t* at, uint64_t limit, uint64_t amount, uint64_t now) {
    if (limit == NOLIMIT) return 0;
    uint64_t cost = amount * 1000000000ULL / limit;           /* ns of budget this request uses */
    if (*at + 1000000000ULL < now) *at = now - 1000000000ULL;
    *at += cost;
    return *at > now ? *at - now : 0;
}
uint64_t cgroup_io_account(uint32_t major, uint32_t minor, uint64_t bytes, bool write, bool discard) {
    struct cgroup* cg = task_cgroup_running();
    if (!cgroup_tracking || !cg || cg == &root_cgroup) return 0;
    uint64_t dev = (uint64_t)major << 20 | minor, delay = 0, now = native_clock_ns();
    for (struct cgroup* g = cg; g && g->parent; g = g->parent) {
        if (!controller_on(g, CT_IO)) continue;
        struct cg_io* d = io_slot(g, dev, true); if (!d) continue;
        if (discard) { d->dbytes += bytes; d->dios++; continue; }
        if (write) { d->wbytes += bytes; d->wios++; } else { d->rbytes += bytes; d->rios++; }
        uint64_t a = bucket(write ? &d->w_at : &d->r_at, write ? d->wbps : d->rbps, bytes, now);
        uint64_t b = bucket(write ? &d->wi_at : &d->ri_at, write ? d->wiops : d->riops, 1, now);
        if (a > delay) delay = a; if (b > delay) delay = b;
    }
    return delay > 2000000000ULL ? 2000000000ULL : delay;
}

void cgroup_init(void) {
    struct cgroup* r = &root_cgroup;
    memset(r, 0, sizeof(*r));
    strcpy(r->name, ""); r->references = 1; r->mode = 0755; r->type = DOMAIN;
    r->max_depth = r->max_descendants = NOLIMIT; r->pids_max = NOLIMIT; r->weight = 100; r->quota = NOLIMIT; r->period = 100000000ULL;
    r->mem_high = r->mem_max = r->swap_max = r->swap_high = NOLIMIT; r->io_weight = 100;
    table[0] = r; live_cgroups = 1; (void)parse_failed;
    recount_flags();
}
/* bpf.c: the device programs of a cgroup, and the hierarchy above it */
void** cgroup_bpf_slot(struct cgroup* cg) { return &cg->bpf; }
struct cgroup* cgroup_parent_of(struct cgroup* cg) { return cg ? cg->parent : NULL; }