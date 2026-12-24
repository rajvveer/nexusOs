/* SYSCALL return campaign: what user code sees after a system call - every register, the flags, RCX = return
 * address and R11 = flags as SYSCALL leaves them - is the same whether the kernel returns with SYSRET (the frame is
 * unchanged) or with IRETQ (a signal was delivered, single-step, sigreturn). entry.asm chooses per return. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

/* in: rbx rcx rdx rsi rdi rbp r8 r9 r10 r11 r12 r13 r14 r15; out: rax, then the same fourteen */
struct probe { uint64_t in[14], out[15], flags_in, flags_out, after, number; };
void probe_syscall(struct probe* p);
__asm__(".intel_syntax noprefix\n"
        ".globl probe_syscall\n"
        "probe_syscall:\n"
        "    push rbx\n    push rbp\n    push r12\n    push r13\n    push r14\n    push r15\n"
        "    push rdi\n"
        "    push qword ptr [rdi + 232]\n"          /* flags_in */
        "    mov rax, [rdi + 256]\n"                /* number */
        "    mov rbx, [rdi + 0]\n    mov rcx, [rdi + 8]\n    mov rdx, [rdi + 16]\n    mov rsi, [rdi + 24]\n"
        "    mov rbp, [rdi + 40]\n    mov r8, [rdi + 48]\n    mov r9, [rdi + 56]\n    mov r10, [rdi + 64]\n"
        "    mov r11, [rdi + 72]\n    mov r12, [rdi + 80]\n    mov r13, [rdi + 88]\n    mov r14, [rdi + 96]\n"
        "    mov r15, [rdi + 104]\n    mov rdi, [rdi + 32]\n"
        "    popfq\n"
        "    syscall\n"
        "probe_after:\n"
        "    pushfq\n"
        "    cld\n"
        "    xchg rdi, [rsp + 8]\n"                 /* rdi = p; the slot keeps RDI as the call left it */
        "    mov [rdi + 112], rax\n    mov [rdi + 120], rbx\n    mov [rdi + 128], rcx\n    mov [rdi + 136], rdx\n"
        "    mov [rdi + 144], rsi\n    mov [rdi + 160], rbp\n    mov [rdi + 168], r8\n    mov [rdi + 176], r9\n"
        "    mov [rdi + 184], r10\n    mov [rdi + 192], r11\n    mov [rdi + 200], r12\n    mov [rdi + 208], r13\n"
        "    mov [rdi + 216], r14\n    mov [rdi + 224], r15\n"
        "    pop rax\n    mov [rdi + 240], rax\n"   /* flags_out */
        "    pop rax\n    mov [rdi + 152], rax\n"   /* RDI after the call */
        "    lea rax, [rip + probe_after]\n    mov [rdi + 248], rax\n"
        "    pop r15\n    pop r14\n    pop r13\n    pop r12\n    pop rbp\n    pop rbx\n"
        "    ret\n"
        ".att_syntax prefix\n");

static atomic_long signals_seen, traps_seen, failures;
static uint64_t parent_pid;
static const uint64_t FLAG_BITS[] = {0x001, 0x004, 0x010, 0x040, 0x080, 0x400, 0x800};   /* CF PF AF ZF SF DF OF */

static void on_alarm(int number) { (void)number; atomic_fetch_add(&signals_seen, 1); syscall(SYS_getpid); }
static void on_trap(int number, siginfo_t* info, void* context) {
    (void)number; (void)info;
    atomic_fetch_add(&traps_seen, 1);
    ((ucontext_t*)context)->uc_mcontext.gregs[REG_EFL] &= ~0x100LL;
}

static uint64_t mix(uint64_t x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; return x ^ (x >> 33); }

/* One system call with every register and flag loaded from `seed`; returns 0 when user state came back intact. */
static int probe_once(uint64_t seed, uint64_t extra_flags, const char* who) {
    struct probe p;
    for (int i = 0; i < 14; i++) p.in[i] = mix(seed * 31 + (uint64_t)i);
    p.flags_in = 0x202 | extra_flags;
    for (unsigned i = 0; i < sizeof FLAG_BITS / sizeof *FLAG_BITS; i++) if (seed >> i & 1) p.flags_in |= FLAG_BITS[i];
    p.number = SYS_getppid;
    probe_syscall(&p);
    const char* wrong = NULL;
    if (p.out[0] != parent_pid) wrong = "rax (result)";
    for (int i = 0; i < 14 && !wrong; i++) {
        if (i == 1 || i == 9) continue;            /* RCX and R11 belong to SYSCALL */
        if (p.out[i + 1] != p.in[i]) wrong = "a general register";
    }
    if (!wrong && p.out[2] != p.after) wrong = "rcx (return address)";
    if (!wrong && p.out[10] != p.flags_in) wrong = "r11 (flags at the call)";
    if (!wrong && p.flags_out != p.flags_in) wrong = "flags after the call";
    if (wrong) {
        atomic_fetch_add(&failures, 1);
        printf("[sysret] FAIL %s: %s changed (seed %llx, flags in %llx out %llx r11 %llx rcx %llx after %llx rax %llx)\n", who, wrong,
               (unsigned long long)seed, (unsigned long long)p.flags_in, (unsigned long long)p.flags_out, (unsigned long long)p.out[10],
               (unsigned long long)p.out[2], (unsigned long long)p.after, (unsigned long long)p.out[0]);
        return 1;
    }
    return 0;
}

static double seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static atomic_long calls_made;
static void* hammer(void* argument) {
    uint64_t seed = (uint64_t)(uintptr_t)argument << 40;
    double end = seconds() + 2.0;
    long calls = 0;
    while (seconds() < end)
        for (int i = 0; i < 2000; i++, calls++) if (probe_once(seed++, 0, "threads")) return NULL;
    atomic_fetch_add(&calls_made, calls);
    return NULL;
}

static void time_up(int number) {   /* the test may be init, which no signal ends that it does not handle */
    (void)number; static const char text[] = "[sysret] FAIL: the time limit ended the test\n";
    if (write(1, text, sizeof(text) - 1) < 0) {}
    _exit(142);
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, time_up); alarm(120);
    parent_pid = (uint64_t)getppid();

    /* 1. plain calls, every flag pattern */
    for (uint64_t seed = 0; seed < 200000; seed++) if (probe_once(seed, 0, "plain")) break;
    if (!failures) printf("[sysret] PASS registers, flags, RCX and R11 across 200000 system calls\n");

    /* 2. the same from four threads while a timer signal interrupts them: returns alternate between the paths,
     *    and tasks switch on interrupts in between */
    struct sigaction alarm_action = {.sa_handler = on_alarm, .sa_flags = SA_RESTART};
    sigaction(SIGPROF, &alarm_action, NULL);
    struct itimerval every = {{0, 500}, {0, 500}}, off = {{0, 0}, {0, 0}};
    setitimer(ITIMER_PROF, &every, NULL);
    pthread_t threads[4];
    for (long i = 0; i < 4; i++) pthread_create(&threads[i], NULL, hammer, (void*)(i + 1));
    for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    setitimer(ITIMER_PROF, &off, NULL);
    long seen = atomic_load(&signals_seen);
    if (!seen) { atomic_fetch_add(&failures, 1); printf("[sysret] FAIL no timer signal was delivered\n"); }
    if (!failures) printf("[sysret] PASS %ld system calls on 4 threads under %ld signals\n", atomic_load(&calls_made), seen);

    /* 3. single-step: TF set at the call comes back in R11 and in the flags, and traps once after the return */
    struct sigaction trap_action = {.sa_sigaction = on_trap, .sa_flags = SA_SIGINFO};
    sigaction(SIGTRAP, &trap_action, NULL);
    for (uint64_t seed = 0; seed < 500 && !failures; seed++) {
        long before = atomic_load(&traps_seen);
        if (probe_once(seed, 0x100, "single-step")) break;
        if (atomic_load(&traps_seen) != before + 1) { atomic_fetch_add(&failures, 1); printf("[sysret] FAIL single-step: %ld traps for one call\n", atomic_load(&traps_seen) - before); }
    }
    if (!failures) printf("[sysret] PASS single-step across 500 system calls: one trap each, after the return\n");

    /* 4. a forked child returns from fork and makes its own calls */
    pid_t child = fork();
    if (!child) {
        parent_pid = (uint64_t)getppid();
        for (uint64_t seed = 0; seed < 50000; seed++) if (probe_once(seed, 0, "child")) _exit(1);
        _exit(0);
    }
    int status = -1;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        atomic_fetch_add(&failures, 1); printf("[sysret] FAIL forked child (status %x)\n", status);
    }
    if (!failures) printf("[sysret] PASS forked child: 50000 system calls\n");

    if (failures) { printf("[sysret] CAMPAIGN FAILED\n"); return 1; }
    printf("[sysret] SYSRET CAMPAIGN PASSED\n");
    return 0;
}
