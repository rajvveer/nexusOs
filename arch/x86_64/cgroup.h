/* cgroup v2 (cgroup.c): the unified hierarchy at /sys/fs/cgroup and its controllers (cpuset, cpu, io, memory, pids),
 * cgroup namespaces, CLONE_INTO_CGROUP. Hooks in process.c (fork/exit, scheduler, user return), memory.c (per-frame
 * memcg ids), reclaim.c (memcg reclaim/OOM scope), shmem.c (cache page kinds), swap.c (swap charges), proc.c (the
 * filesystem), kernel.c (mkdir/rmdir/chown/statfs). Every hook is gated by one of the flags below, which stay false
 * while only the root cgroup exists, so the fast paths cost one load.
 * Locking: the tree, membership and limits change under the big kernel lock; the memory counters under memcg_lock
 * (a leaf spinlock taken after pmm_lock is released); the cpu accounting under sched_lock (task_yield/pick). */
#ifndef NEXUS_CGROUP_H
#define NEXUS_CGROUP_H
#include "../../kernel/types.h"
struct cgroup;
struct cgroup_ns;
struct linux_stat;
struct directory_item;
struct registers;
struct address_space;

extern volatile bool cgroup_tracking;    /* a non-root cgroup exists: cpu usage accounting at task_yield */
extern volatile bool cgroup_sched_on;    /* some cgroup has the cpu controller: group pick, cpu.max */
extern volatile bool cgroup_return_work; /* a frozen cgroup or memory.high excess: work at the return to user mode */
extern volatile bool memcg_on;           /* some cgroup has the memory controller: per-frame charges */

/* ---- process.c ---- */
struct cgroup* cgroup_root(void);
/* fork/clone: the child's cgroup (`into` from CLONE_INTO_CGROUP, else the parent's); charges pids. 0 or -EAGAIN etc. */
int cgroup_fork_prepare(struct cgroup* parent, struct cgroup* into, bool thread, struct cgroup** out);
void cgroup_fork_cancel(struct cgroup* cg);                 /* the clone failed after prepare */
void cgroup_fork_commit(struct cgroup* cg, bool new_process);
void cgroup_task_exit(struct cgroup* cg, bool last_thread); /* the task became a zombie */
void cgroup_task_release(struct cgroup* cg);                /* the zombie is reaped (pids uncharge, reference) */
void cgroup_account(struct cgroup* cg, uint64_t ns);        /* task_yield: cpu time, the groups' virtual time (sched_lock held) */
/* cpu.max (sched_lock held): `ns` more run time, charged at every tick (should_preempt) and when the task leaves its CPU;
 * returns when the first throttled level gets its next quota (the caller arms that deadline), 0: none is throttled */
uint64_t cgroup_cpu_charge(struct cgroup* cg, uint64_t ns);
uint32_t cgroup_cpuset(struct cgroup* cg);                  /* its CPUs as a mask, 0: every CPU */
void task_kick_waiting(void);                               /* process.c (sched_lock held): runnable tasks may have become eligible */
/* Group pick (sched_lock held): the entity under `level` that `task_cg` competes as: NULL = the task itself (it is in
 * level's scheduling domain), CGROUP_SKIP = not runnable now (outside level, throttled), else the child group. */
#define CGROUP_SKIP ((struct cgroup*)1)
struct cgroup* cgroup_sched_child(struct cgroup* task_cg, struct cgroup* level);
uint64_t cgroup_sched_vruntime(struct cgroup* cg, uint64_t ran);   /* with `ran` ns of run time not yet accounted */
void cgroup_sched_picked(struct cgroup* cg, struct cgroup* level, uint64_t vruntime);   /* cg NULL: a task of level with vruntime */
uint64_t cgroup_sched_floor(struct cgroup* task_cg);        /* task_ready: the virtual clock of the task's scheduling level */
void cgroup_cpu_expire(uint64_t now);                       /* trap64 deadline pass: quota periods (big lock) */
bool cgroup_user_return(void);                              /* trap64 leave: freezer, memory.high (big lock); true: slept */
struct cgroup_ns* cgroup_ns_root(void);
struct cgroup_ns* cgroup_ns_get(struct cgroup_ns* ns);      /* +1 reference (clone) */
void cgroup_ns_put(struct cgroup_ns* ns);
struct cgroup_ns* cgroup_ns_new(struct cgroup* at, int* error); /* CLONE_NEWCGROUP */
uint64_t cgroup_ns_inode(struct cgroup_ns* ns);
struct user_namespace* cgroup_ns_owner(struct cgroup_ns* ns);
int cgroup_ns_setns(struct cgroup_ns* target);              /* setns(CLONE_NEWCGROUP) of the current task */

/* ---- memory.c / reclaim.c / shmem.c / swap.c ---- */
#define MEMCG_ID_BITS 14
#define MEMCG_KIND_SHIFT 14
enum { MEMCG_KERNEL = 0, MEMCG_ANON = 1, MEMCG_FILE = 2, MEMCG_SHMEM = 3 };
uint16_t memcg_charge_frames(uint64_t pages, bool user);    /* zone_alloc: tag for the frames, 0 = root/none; user pages may fail -> 0xFFFF */
void memory_frame_memcg_kind(uint64_t frame, unsigned kind); /* memory.c: re-tag a charged frame (file/shmem cache page) */
bool memory_frame_in_memcg_scope(uint64_t frame);            /* memory.c: its tag belongs to memcg_scope's subtree */
uint16_t memory_frame_memcg(uint64_t frame);                 /* memory.c: the frame's tag (swap.c) */
#define MEMCG_REFUSED 0xFFFFu
void memcg_uncharge(uint16_t tag, uint64_t pages);          /* page_free / zone_alloc rollback */
uint16_t memcg_set_kind(uint16_t tag, unsigned kind);       /* shmem.c: a cache page (the new tag) */
bool memcg_failed_pending(void);                            /* reclaim.c: the last user allocation hit memory.max */
bool memcg_reclaim_direct(unsigned pages, bool may_oom);    /* reclaim.c: scoped reclaim + memcg OOM */
bool memcg_space_in_scope(struct address_space* space);    /* vm_reclaim.inc: reclaim restricted to a memcg */
bool memcg_tag_in_scope(uint16_t tag);                      /* shmem.c: cache page belongs to the scoped memcg */
extern struct cgroup* volatile memcg_scope;                 /* non-NULL during a scoped reclaim */
bool memcg_oom_candidate(uint32_t pid);                     /* reclaim.c oom_kill: inside the scope */
bool memcg_swap_charge(uint16_t tag);                       /* swap.c: a page of `tag` may go to swap (charged) */
void memcg_swap_uncharge(uint16_t tag);
bool memcg_space_protected(struct address_space* space, unsigned priority);   /* vm_reclaim.inc: memory.min/low */
uint64_t cgroup_io_account(uint32_t major, uint32_t minor, uint64_t bytes, bool write, bool discard);   /* blockdev.c: delay ns */

/* ---- proc.c (the filesystem) / kernel.c ---- */
#define CGROUP_DEV 13                                       /* st_dev of cgroupfs files (statfs: CGROUP2_SUPER_MAGIC) */
bool cgroupfs_path(const char* path);
int cgroupfs_resolve(const char* path, uint32_t* node, uint32_t* generation);
int cgroupfs_stat(uint32_t node, uint32_t generation, struct linux_stat* st);
bool cgroupfs_directory(uint32_t node);
int cgroupfs_open_check(uint32_t node, uint32_t generation, uint64_t flags);
int64_t cgroupfs_read(uint32_t node, uint32_t generation, uint64_t address, uint64_t count, uint64_t offset);
int64_t cgroupfs_write(uint32_t node, uint32_t generation, uint64_t address, uint64_t count);
int cgroupfs_entry(uint32_t node, uint32_t generation, uint64_t position, struct directory_item* item);
int cgroupfs_node_path(uint32_t node, char* out, unsigned capacity);
int cgroupfs_mkdir(const char* path, uint32_t mode);         /* kernel.c directory_change */
int cgroupfs_rmdir(const char* path);
int cgroupfs_chown(const char* path, uint32_t uid, uint32_t gid);   /* kernel ids, ~0 = keep */
int cgroupfs_chmod(const char* path, uint32_t mode);
struct cgroup* cgroupfs_directory_of(uint32_t node, uint32_t generation);   /* CLONE_INTO_CGROUP fd */
int cgroup_proc_text(uint32_t tid, char* out, unsigned capacity);  /* /proc/PID/cgroup */
int cgroup_proc_cgroups(char* out, unsigned capacity);              /* /proc/cgroups */
int cgroup_attach_check(struct cgroup* to);                         /* CLONE_INTO_CGROUP permission/state */
void cgroup_init(void);
unsigned cgroup_count(void);                                         /* live cgroups (tests: all reclaimed) */
#endif
