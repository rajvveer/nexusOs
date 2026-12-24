/* In-kernel sampling profiler (perfprof.c; boot option perf.prof). Hooks cost one predicted branch while it is off. */
#ifndef NEXUS_PERFPROF_H
#define NEXUS_PERFPROF_H
/* include after native.h (the kernel's own integer and bool types) */
struct registers;
extern bool perfprof_on;
void perfprof_init(void);                                              /* kernel64_main: allocates the table when enabled */
uint16_t perfprof_bucket(const struct registers* r);                   /* system call number / fault / interrupt class */
void perfprof_trap(const struct registers* r, const char* comm, uint32_t pid);   /* trap64: timer interrupts are samples */
void perfprof_lock_acquired(uint64_t started, uint64_t caller);        /* smp.c: big-lock wait (caller: acquiring site) */
void perfprof_lock_released(void);                                     /* smp.c: big-lock hold */
void perfprof_nobkl(uint16_t call);                                    /* lock3b: process.c, a call without the big lock */
void perfprof_slow(uint16_t bucket, uint64_t ns, uint32_t tid);         /* process.c: a pid-1 kernel entry took ns */
void perfprof_late(uint64_t ns, uint32_t tid);                          /* process.c: a pid-1 thread waited ns to run */
void perfprof_wait(const char* what, uint16_t bucket, uint64_t ns);     /* pid 1 waited ns for the big lock / the disk barrier */
#endif
