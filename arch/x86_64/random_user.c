/* Kernel CRNG ABI conformance (/bin/random64; tests/test_x64_random.py, campaign /nexus/test-random).
 *   random64 0   user, CRNG ready: getrandom flags/lengths/faults, /dev/random + /dev/urandom read/write/poll/stat,
 *                ioctls refused (EPERM) or EINVAL, /proc/sys/kernel/random, AT_RANDOM per exec, fork safety, threads,
 *                statistical sanity of 1 MiB from each interface, throughput
 *   random64 r   root, CRNG ready: RNDADDTOENTCNT/RNDADDENTROPY/RNDZAPENTCNT/RNDCLEARPOOL/RNDRESEEDCRNG with hostile
 *                arguments, sysctl writes (accepted and ignored), 0444 files refused
 *   random64 b   user, CRNG NOT ready (random.jitter=off, no RDRAND/virtio-rng/seed): EAGAIN paths, GRND_INSECURE,
 *                /dev/urandom still answers, poll shows no POLLIN
 *   random64 B   root, CRNG NOT ready: readers (uid 1000) block in getrandom, read(/dev/random), poll and epoll; a
 *                signal interrupts a blocked getrandom (EINTR); RNDADDENTROPY with 256 bits wakes them all
 *   random64 a   (internal) print AT_RANDOM in hex */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#define RNDGETENTCNT 0x80045200
#define RNDADDTOENTCNT 0x40045201
#define RNDGETPOOL 0x80085202
#define RNDADDENTROPY 0x40085203
#define RNDZAPENTCNT 0x5204
#define RNDCLEARPOOL 0x5206
#define RNDRESEEDCRNG 0x5207
#ifndef GRND_INSECURE
#define GRND_INSECURE 4
#endif

static int failures;
#define CHECK(c) do { if (!(c)) { printf("[64] RANDOM USER FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); failures++; } } while (0)
static long grnd(void* b, size_t n, unsigned long flags) { return syscall(SYS_getrandom, b, n, flags); }
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long slurp(const char* path, char* buf, long cap) {
    int fd = open(path, O_RDONLY); if (fd < 0) return -1;
    long n = read(fd, buf, cap - 1); close(fd); buf[n > 0 ? n : 0] = 0; return n;
}
static int number(const char* path) { char b[64]; return slurp(path, b, sizeof(b)) > 0 ? atoi(b) : -1; }
static int uuid_v4(const char* s) {
    if (strlen(s) != 37 || s[36] != '\n') return 0;
    for (int i = 0; i < 36; i++) { if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return 0; } else if (!strchr("0123456789abcdef", s[i])) return 0; }
    return s[14] == '4' && strchr("89ab", s[19]) != NULL;
}

/* ---- statistics on a buffer (all generous 6-sigma style bounds: a correct generator never fails them) ---- */
static int cmp16(const void* a, const void* b) { return memcmp(a, b, 16); }
static void statistics(const char* what, uint8_t* p, size_t n) {
    uint64_t ones = 0, counts[256] = {0}, runs = 1; int last = p[0] & 1;
    for (size_t i = 0; i < n; i++) { ones += __builtin_popcount(p[i]); counts[p[i]]++; }
    for (size_t i = 0; i < n * 8; i++) { int bit = (p[i >> 3] >> (i & 7)) & 1; if (i && bit != last) runs++; last = bit; }
    double bits = (double)n * 8, chi = 0, expect = (double)n / 256;
    for (int i = 0; i < 256; i++) chi += (counts[i] - expect) * (counts[i] - expect) / expect;
    double mono_sigma = (ones - bits / 2) / (0.5 * __builtin_sqrt(bits)), runs_sigma = (runs - bits / 2) / (0.5 * __builtin_sqrt(bits));
    double corr = 0; for (size_t i = 0; i + 1 < n; i++) corr += ((double)p[i] - 127.5) * ((double)p[i + 1] - 127.5);
    corr /= (double)(n - 1) * 5461.25;   /* variance of a uniform byte */
    uint8_t (*blocks)[16] = malloc(n); memcpy(blocks, p, n); qsort(blocks, n / 16, 16, cmp16);
    int duplicates = 0; for (size_t i = 1; i < n / 16; i++) if (!memcmp(blocks[i], blocks[i - 1], 16)) duplicates++;
    free(blocks);
    printf("[64] RANDOM STATS %s bytes=%zu monobit_sigma=%.2f chi2=%.1f runs_sigma=%.2f serial_corr=%.5f dup16=%d\n", what, n, mono_sigma, chi, runs_sigma, corr, duplicates);
    CHECK(mono_sigma > -6 && mono_sigma < 6); CHECK(chi < 400 && chi > 140); CHECK(runs_sigma > -6 && runs_sigma < 6);
    CHECK(corr > -0.01 && corr < 0.01); CHECK(duplicates == 0);
}

static void* thread_body(void* arg) {
    uint8_t* out = arg;
    for (int i = 0; i < 1000; i++) if (grnd(out + 64 * i, 64, 0) != 64) return (void*)1;
    return NULL;
}
static void at_random_child_values(char out[3][40]) {
    for (int k = 0; k < 2; k++) {
        int p[2]; CHECK(pipe(p) == 0);
        pid_t pid = fork();
        if (!pid) { dup2(p[1], 1); execl("/bin/random64", "random64", "a", (char*)NULL); _exit(127); }
        close(p[1]); long n = read(p[0], out[k], 39); out[k][n > 0 ? n : 0] = 0; close(p[0]);
        int status; waitpid(pid, &status, 0); CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0 && n == 33);
    }
}

static void ready_checks(int root) {
    uint8_t a[64], b[64];
    CHECK(grnd(a, 64, 0) == 64 && grnd(b, 64, 0) == 64 && memcmp(a, b, 64));
    CHECK(grnd(a, 16, GRND_NONBLOCK) == 16 && grnd(a, 16, GRND_RANDOM) == 16 && grnd(a, 16, GRND_INSECURE) == 16);
    CHECK(grnd(a, 16, GRND_RANDOM | GRND_NONBLOCK) == 16);
    errno = 0; CHECK(grnd(a, 16, 8) == -1 && errno == EINVAL);
    errno = 0; CHECK(grnd(a, 16, GRND_RANDOM | GRND_INSECURE) == -1 && errno == EINVAL);
    errno = 0; CHECK(grnd(a, 16, 0x100000000UL) == 16);                       /* unsigned int flags: upper half ignored */
    CHECK(grnd(a, 0, 0) == 0); CHECK(grnd(NULL, 0, 0) == 0);
    errno = 0; CHECK(grnd(NULL, 16, 0) == -1 && errno == EFAULT);
    errno = 0; CHECK(grnd((void*)0xFFFF800000001000UL, 16, 0) == -1 && errno == EFAULT);   /* kernel half */
    errno = 0; CHECK(grnd((void*)0x7FFFFFFFF000UL, 0x2000, 0) == -1 && errno == EFAULT);  /* crosses the user top */
    uint8_t* map = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(map != MAP_FAILED && munmap(map + 4096, 4096) == 0);
    CHECK(grnd(map + 4096 - 100, 200, 0) == 100);                               /* short count at the hole */
    CHECK(grnd(map + 4096 - 20, 32, 0) == 20);                                  /* <= 32 bytes: the key words, partial too */
    CHECK(grnd(map, (size_t)-1, 0) == 4096);                                    /* MAX_RW_COUNT clamp, stops at the hole */
    CHECK(mprotect(map + 8192, 4096, PROT_READ) == 0);
    errno = 0; CHECK(grnd(map + 8192, 64, 0) == -1 && errno == EFAULT);         /* read-only page */
    munmap(map, 4096); munmap(map + 8192, 4096);
    /* devices */
    struct stat st;
    CHECK(stat("/dev/random", &st) == 0 && S_ISCHR(st.st_mode) && (st.st_mode & 0777) == 0666 && major(st.st_rdev) == 1 && minor(st.st_rdev) == 8);
    CHECK(stat("/dev/urandom", &st) == 0 && S_ISCHR(st.st_mode) && (st.st_mode & 0777) == 0666 && major(st.st_rdev) == 1 && minor(st.st_rdev) == 9);
    int r = open("/dev/random", O_RDWR), u = open("/dev/urandom", O_RDWR | O_NONBLOCK);
    CHECK(r >= 0 && u >= 0);
    static uint8_t big[1 << 20];
    CHECK(read(r, big, 4096) == 4096 && read(u, big, 4096) == 4096);
    CHECK(write(r, "user entropy, not credited", 26) == 26 && write(u, big, 4096) == 4096);
    errno = 0; CHECK(write(u, NULL, 16) == -1 && errno == EFAULT);
    errno = 0; CHECK(read(u, NULL, 16) == -1 && errno == EFAULT);
    struct pollfd pf = {r, POLLIN | POLLOUT | POLLRDNORM, 0};
    CHECK(poll(&pf, 1, 0) == 1 && (pf.revents & POLLIN) && (pf.revents & POLLOUT) && (pf.revents & POLLRDNORM));
    int ep = epoll_create1(0); struct epoll_event ev = {.events = EPOLLIN, .data.u32 = 7};
    CHECK(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, r, &ev) == 0 && epoll_wait(ep, &ev, 1, 0) == 1 && ev.data.u32 == 7);
    close(ep);
    int count = -1; CHECK(ioctl(r, RNDGETENTCNT, &count) == 0 && count == 256);
    errno = 0; CHECK(ioctl(u, RNDGETENTCNT, NULL) == -1 && errno == EFAULT);
    errno = 0; CHECK(ioctl(u, RNDGETPOOL, big) == -1 && errno == EINVAL);
    errno = 0; CHECK(ioctl(u, 0x5299, 0) == -1 && errno == EINVAL);
    if (!root) {
        int bits = 64; struct { int count, size; uint32_t data[4]; } add = {64, 16, {1, 2, 3, 4}};
        errno = 0; CHECK(ioctl(r, RNDADDTOENTCNT, &bits) == -1 && errno == EPERM);
        errno = 0; CHECK(ioctl(r, RNDADDENTROPY, &add) == -1 && errno == EPERM);
        errno = 0; CHECK(ioctl(r, RNDZAPENTCNT, 0) == -1 && errno == EPERM);
        errno = 0; CHECK(ioctl(r, RNDCLEARPOOL, 0) == -1 && errno == EPERM);
        errno = 0; CHECK(ioctl(r, RNDRESEEDCRNG, 0) == -1 && errno == EPERM);
    }
    close(r); close(u);
    /* the persistent seed (when this disk has one) is root-only: ext4 root 0600, FAT32 root-private /var/lib/nexus */
    int seed = open("/var/lib/nexus/random-seed", O_RDONLY);
    if (!root) { CHECK(seed < 0 && (errno == EACCES || errno == ENOENT)); if (seed < 0 && errno == EACCES) puts("[64] RANDOM SEED PRIVATE"); }
    if (seed >= 0) close(seed);
    /* /proc/sys/kernel/random */
    char text[128], text2[128];
    const char* names[] = {"boot_id", "entropy_avail", "poolsize", "urandom_min_reseed_secs", "uuid", "write_wakeup_threshold"};
    DIR* dir = opendir("/proc/sys/kernel/random"); int seen = 0;
    for (struct dirent* e; dir && (e = readdir(dir));) for (int i = 0; i < 6; i++) if (!strcmp(e->d_name, names[i])) seen |= 1 << i;
    if (dir) closedir(dir);
    CHECK(seen == 63);
    CHECK(slurp("/proc/sys/kernel/random/boot_id", text, sizeof(text)) == 37 && uuid_v4(text));
    CHECK(slurp("/proc/sys/kernel/random/boot_id", text2, sizeof(text2)) == 37 && !strcmp(text, text2));
    CHECK(slurp("/proc/sys/kernel/random/uuid", text, sizeof(text)) == 37 && uuid_v4(text));
    CHECK(slurp("/proc/sys/kernel/random/uuid", text2, sizeof(text2)) == 37 && uuid_v4(text2) && strcmp(text, text2));
    CHECK(number("/proc/sys/kernel/random/entropy_avail") == 256 && number("/proc/sys/kernel/random/poolsize") == 256);
    CHECK(number("/proc/sys/kernel/random/urandom_min_reseed_secs") == 60 && number("/proc/sys/kernel/random/write_wakeup_threshold") == 256);
    CHECK(stat("/proc/sys/kernel/random/entropy_avail", &st) == 0 && (st.st_mode & 0777) == 0444);
    CHECK(stat("/proc/sys/kernel/random/write_wakeup_threshold", &st) == 0 && (st.st_mode & 0777) == 0644);
    errno = 0; CHECK(open("/proc/sys/kernel/random/entropy_avail", O_WRONLY) == -1 && errno == EACCES);
    errno = 0; CHECK(open("/proc/sys/kernel/random/poolsize", O_WRONLY) == -1 && errno == EACCES);
    if (!root) { errno = 0; CHECK(open("/proc/sys/kernel/random/write_wakeup_threshold", O_WRONLY) == -1 && errno == EACCES); }
    else {
        int fd = open("/proc/sys/kernel/random/write_wakeup_threshold", O_WRONLY); CHECK(fd >= 0 && write(fd, "1024\n", 5) == 5); close(fd);
        fd = open("/proc/sys/kernel/random/urandom_min_reseed_secs", O_WRONLY); CHECK(fd >= 0 && write(fd, "7\n", 2) == 2); close(fd);
        CHECK(number("/proc/sys/kernel/random/write_wakeup_threshold") == 256 && number("/proc/sys/kernel/random/urandom_min_reseed_secs") == 60);
    }
    /* AT_RANDOM: 16 fresh bytes per exec */
    const uint8_t* at = (const uint8_t*)getauxval(AT_RANDOM); char mine[40] = "", kids[3][40];
    CHECK(at != NULL);
    if (at) for (int i = 0; i < 16; i++) sprintf(mine + 2 * i, "%02x", at[i]);
    at_random_child_values(kids);
    CHECK(strcmp(kids[0], kids[1]) && strncmp(kids[0], mine, 32) && strncmp(kids[1], mine, 32));
    /* fork safety: parent and child draw different bytes (getrandom, /dev/urandom, arc4random) */
    int p[2]; CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (!pid) {
        uint8_t c[48]; grnd(c, 16, 0); int fd = open("/dev/urandom", O_RDONLY); if (read(fd, c + 16, 16) != 16) _exit(1); close(fd);
        arc4random_buf(c + 32, 16); if (write(p[1], c, 48) != 48) _exit(1); _exit(0);
    }
    uint8_t mine3[48], child3[48]; grnd(mine3, 16, 0); { int fd = open("/dev/urandom", O_RDONLY); CHECK(read(fd, mine3 + 16, 16) == 16); close(fd); }
    arc4random_buf(mine3 + 32, 16);
    close(p[1]); CHECK(read(p[0], child3, 48) == 48); close(p[0]); waitpid(pid, NULL, 0);
    CHECK(memcmp(mine3, child3, 16) && memcmp(mine3 + 16, child3 + 16, 16) && memcmp(mine3 + 32, child3 + 32, 16));
    /* threads: 4 x 1000 draws, all distinct */
    uint8_t* t = malloc(4 * 64000); pthread_t th[4];
    for (int i = 0; i < 4; i++) CHECK(pthread_create(&th[i], NULL, thread_body, t + 64000 * i) == 0);
    for (int i = 0; i < 4; i++) { void* ret; pthread_join(th[i], &ret); CHECK(ret == NULL); }
    qsort(t, 4000, 64, cmp16); int dup = 0; for (int i = 1; i < 4000; i++) if (!memcmp(t + 64 * i, t + 64 * (i - 1), 64)) dup++;
    CHECK(dup == 0); free(t);
    /* statistics */
    for (size_t off = 0; off < sizeof(big); off += 65536) CHECK(grnd(big + off, 65536, 0) == 65536);
    statistics("getrandom", big, sizeof(big));
    int ufd = open("/dev/urandom", O_RDONLY); long got = 0; while (got < (long)sizeof(big)) { long n = read(ufd, big + got, sizeof(big) - got); if (n <= 0) break; got += n; } close(ufd);
    CHECK(got == (long)sizeof(big)); statistics("urandom", big, sizeof(big));
    /* throughput (reported; the CRNG must stay cheap) */
    double t0 = now_s(); for (int i = 0; i < 256; i++) grnd(big, 65536, 0); double t1 = now_s();
    for (int i = 0; i < 100000; i++) grnd(big, 16, 0); double t2 = now_s();
    printf("[64] RANDOM PERF bulk_MBps=%.0f small16_ns=%.0f\n", 16.0 / (t1 - t0), (t2 - t1) * 1e9 / 100000); fflush(stdout);
}

static void root_checks(void) {
    int r = open("/dev/random", O_RDONLY); CHECK(r >= 0);   /* ioctls need no write access (Linux) */
    int bits = -1; struct { int count, size; uint32_t data[8]; } add = {-5, 16, {0}};
    errno = 0; CHECK(ioctl(r, RNDADDTOENTCNT, &bits) == -1 && errno == EINVAL);
    errno = 0; CHECK(ioctl(r, RNDADDTOENTCNT, NULL) == -1 && errno == EFAULT);
    bits = 8; CHECK(ioctl(r, RNDADDTOENTCNT, &bits) == 0);
    errno = 0; CHECK(ioctl(r, RNDADDENTROPY, &add) == -1 && errno == EINVAL);              /* negative count */
    add.count = 8; add.size = -1; errno = 0; CHECK(ioctl(r, RNDADDENTROPY, &add) == -1 && errno == EFAULT);   /* negative size */
    uint8_t* map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); munmap(map + 4096, 4096);
    int* tail = (int*)(map + 4096 - 24); tail[0] = 8; tail[1] = 64;                          /* buffer runs into the hole */
    errno = 0; CHECK(ioctl(r, RNDADDENTROPY, tail) == -1 && errno == EFAULT);
    tail[1] = 1 << 30; errno = 0; CHECK(ioctl(r, RNDADDENTROPY, tail) == -1 && errno == EFAULT);
    errno = 0; CHECK(ioctl(r, RNDADDENTROPY, map + 4096) == -1 && errno == EFAULT);         /* header unmapped */
    errno = 0; CHECK(ioctl(r, RNDADDENTROPY, (void*)0xFFFF800000000000UL) == -1 && errno == EFAULT);
    add.count = 0x7FFFFFFF; add.size = 32; CHECK(ioctl(r, RNDADDENTROPY, &add) == 0);      /* huge credit: capped at the pool size */
    add.count = 8; add.size = 0; CHECK(ioctl(r, RNDADDENTROPY, &add) == 0);
    munmap(map, 4096);
    int count = 0; CHECK(ioctl(r, RNDGETENTCNT, &count) == 0 && count == 256);
    CHECK(ioctl(r, RNDZAPENTCNT, 0) == 0 && ioctl(r, RNDCLEARPOOL, 0) == 0);                 /* no-ops since Linux 5.18 */
    CHECK(ioctl(r, RNDGETENTCNT, &count) == 0 && count == 256);
    CHECK(ioctl(r, RNDRESEEDCRNG, 0) == 0);
    uint8_t a[32], b[32]; CHECK(grnd(a, 32, 0) == 32 && grnd(b, 32, 0) == 32 && memcmp(a, b, 32));
    close(r);
}

static void unready_checks(void) {
    uint8_t a[64];
    int avail = number("/proc/sys/kernel/random/entropy_avail");
    printf("[64] RANDOM UNREADY entropy_avail=%d\n", avail); fflush(stdout);
    CHECK(avail >= 0 && avail < 256);
    errno = 0; CHECK(grnd(a, 16, GRND_NONBLOCK) == -1 && errno == EAGAIN);
    errno = 0; CHECK(grnd(a, 16, GRND_NONBLOCK | GRND_RANDOM) == -1 && errno == EAGAIN);
    CHECK(grnd(a, 64, GRND_INSECURE) == 64 && grnd(a, 64, GRND_INSECURE | GRND_NONBLOCK) == 64);
    int r = open("/dev/random", O_RDONLY | O_NONBLOCK), u = open("/dev/urandom", O_RDONLY);
    errno = 0; CHECK(read(r, a, 16) == -1 && errno == EAGAIN);
    CHECK(read(u, a, 64) == 64);                                          /* /dev/urandom never blocks */
    struct pollfd pf = {r, POLLIN | POLLOUT, 0}; CHECK(poll(&pf, 1, 0) == 1 && pf.revents == POLLOUT);
    int count = 0; CHECK(ioctl(r, RNDGETENTCNT, &count) == 0 && count < 256);
    errno = 0; CHECK(ioctl(r, RNDRESEEDCRNG, 0) == -1 && errno == (getuid() ? EPERM : ENODATA));   /* root: not seeded yet */
    close(r); close(u);
}
static void on_alarm(int s) { (void)s; }
static pid_t blocked_reader(int kind) {   /* 0 getrandom, 1 read(/dev/random), 2 poll, 3 epoll, 4 getrandom interrupted by a signal */
    pid_t pid = fork();
    if (pid) return pid;
    if (setgid(1000) || setuid(1000)) _exit(90);
    uint8_t b[32]; int fd;
    switch (kind) {
    case 0: _exit(grnd(b, 32, 0) == 32 ? 0 : 1);
    case 1: fd = open("/dev/random", O_RDONLY); _exit(read(fd, b, 32) == 32 ? 0 : 2);
    case 2: { fd = open("/dev/random", O_RDONLY); struct pollfd pf = {fd, POLLIN, 0}; _exit(poll(&pf, 1, 20000) == 1 && (pf.revents & POLLIN) ? 0 : 3); }
    case 3: { fd = open("/dev/random", O_RDONLY); int ep = epoll_create1(0); struct epoll_event ev = {.events = EPOLLIN};
              epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev); _exit(epoll_wait(ep, &ev, 1, 20000) == 1 ? 0 : 4); }
    default: { struct sigaction sa = {0}; sa.sa_handler = on_alarm; sigaction(SIGALRM, &sa, NULL);   /* no SA_RESTART */
               alarm(1); errno = 0; long n = grnd(b, 32, 0); _exit(n == -1 && errno == EINTR ? 0 : 5); }
    }
}
static void blocking_checks(void) {
    pid_t kids[5]; for (int k = 0; k < 5; k++) kids[k] = blocked_reader(k);
    usleep(400000);
    for (int k = 0; k < 4; k++) { int status; CHECK(waitpid(kids[k], &status, WNOHANG) == 0); }   /* still waiting */
    int status; CHECK(waitpid(kids[4], &status, 0) == kids[4] && WIFEXITED(status) && WEXITSTATUS(status) == 0);   /* EINTR */
    int r = open("/dev/random", O_RDONLY);
    struct { int count, size; uint8_t data[64]; } add = {256, 64, {0}};
    int u = open("/dev/urandom", O_RDONLY); CHECK(read(u, add.data, 64) == 64); close(u);   /* stand-in for an external entropy source */
    double t0 = now_s();
    CHECK(ioctl(r, RNDADDENTROPY, &add) == 0);
    for (int k = 0; k < 4; k++) { CHECK(waitpid(kids[k], &status, 0) == kids[k] && WIFEXITED(status) && WEXITSTATUS(status) == 0); }
    printf("[64] RANDOM BLOCKED READERS WOKEN in %.0f ms\n", (now_s() - t0) * 1000); fflush(stdout);
    int count = 0; CHECK(ioctl(r, RNDGETENTCNT, &count) == 0 && count == 256);
    uint8_t b[16]; CHECK(grnd(b, 16, GRND_NONBLOCK) == 16);
    close(r);
}

int main(int argc, char** argv) {
    char mode = argc > 1 ? argv[1][0] : '0';
    if (mode == 'a') { const uint8_t* at = (const uint8_t*)getauxval(AT_RANDOM); if (!at) return 1; for (int i = 0; i < 16; i++) printf("%02x", at[i]); printf("\n"); return 0; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("[64] RANDOM USER mode=%c uid=%d\n", mode, (int)getuid());
    if (mode == '0') ready_checks(0);
    else if (mode == 'r') { ready_checks(1); root_checks(); }
    else if (mode == 'b') unready_checks();
    else if (mode == 'B') { unready_checks(); blocking_checks(); ready_checks(1); root_checks(); }
    else return 2;
    printf(failures ? "[64] RANDOM USER FAILED mode=%c failures=%d\n" : "[64] RANDOM USER PASS mode=%c\n", mode, failures);
    return failures ? 1 : 0;
}
