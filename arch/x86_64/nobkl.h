/* System calls without the big kernel lock (lock3b, wave 3b): see nobkl.c. Include after native.h. */
#ifndef NEXUS_NOBKL_H
#define NEXUS_NOBKL_H
struct registers;
struct address_space;
#define NOBKL_SLOW ((int64_t)1 << 62)   /* = process.c FUTEX_SLOW: take the locked path (native_dispatch) instead */
bool nobkl_wanted(const struct registers* r, uint8_t seccomp_mode);   /* trap64: futex or a BKL-free call, seccomp allows it */
int64_t syscall_nobkl(struct registers* r);                            /* trap64: the call, or NOBKL_SLOW */
bool nobkl_enabled(void);                                              /* boot option nobkl=off disables the new paths */
enum { LOCK3B_LAZYTLB, LOCK3B_WAKEDEFER, LOCK3B_BREAK, LOCK3B_FUTEXTO, LOCK3B_FEATURES };
void smp_tlb_shootdown_lazy(uint64_t root);   /* smp.c: a shootdown that freed no page table (halted CPUs flush at wake) */
bool lock3b_on(unsigned feature);   /* the other lock3b changes: off with nobkl=off or lock3b.no<feature> (A/B) */
/* helpers in the files that own the state (none takes the big lock) */
bool seccomp_allows_unlocked(const struct registers* r);              /* seccomp.c: SECCOMP_RET_ALLOW for the running task */
int64_t random_getrandom_unlocked(uint64_t address, uint64_t length, uint64_t flags);   /* random.c: or NOBKL_SLOW */
bool native_clock_unlocked(uint32_t id, uint64_t* value, bool resolution);             /* kernel.c: clocks without task state */
uint32_t task_nobkl_pid(bool thread);                                  /* process.c: getpid / gettid as the caller sees them */
uint64_t task_nobkl_affinity(void);                                    /* process.c: sched_getaffinity(0) mask */
bool rseq_user_return_unlocked(struct registers* r);                  /* kabi3.c: false = run rseq_user_return under the lock */
struct address_space* task_nobkl_space(void);                          /* process.c: the caller's address space */
int64_t space_map_unlocked(uint64_t address, uint64_t length, uint64_t prot, uint64_t flags, uint64_t offset);   /* vm_nobkl.inc */
int64_t space_protect_unlocked(uint64_t address, uint64_t length, uint64_t prot);
int64_t space_advise_unlocked(uint64_t address, uint64_t length, int64_t advice);
#endif
