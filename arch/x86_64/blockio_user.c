/* Disk waits without the big kernel lock (tests/test_x64_blockio.py boots this as /sbin/init, as root, on 2+ CPUs).
 * A syscall-heavy CPU-bound loop (getppid/clock_gettime system calls and pipe round trips with a helper) measures its
 * rate alone and while an I/O child does synchronous disk I/O (write + fsync of 4 MiB blocks, then cold reads after
 * drop_caches); the rate of the I/O is measured beside the loop and alone. Short windows take turns, ROUNDS times: the
 * numbers that are compared come from the same seconds, whatever else the host does. The harness compares kernels.
 * Lines "[64] BLOCKIO ..."; "[64] BLOCKIO FAIL line=N" on errors. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { dprintf(2, "[64] BLOCKIO FAIL line=%d errno=%d (%s)\n", __LINE__, errno, #x); _exit(99); } } while (0)
static double now(void) { struct timespec t; syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

#define ROUNDS 4
struct sum { double amount, seconds; };
/* Syscall loop for `seconds`: real system calls (no vDSO) and pipe round trips through a helper process. */
static void syscall_loop(double seconds, struct sum* sum) {
    int to[2], from[2]; CHECK(pipe(to) == 0 && pipe(from) == 0);
    pid_t echo = fork(); CHECK(echo >= 0);
    if (!echo) { char c; close(to[1]); close(from[0]); while (read(to[0], &c, 1) == 1) if (write(from[1], &c, 1) != 1) break; _exit(0); }
    close(to[0]); close(from[1]);
    uint64_t calls = 0; double start = now(), end = start + seconds;
    while (now() < end) {
        for (int i = 0; i < 200; i++) { syscall(SYS_getppid); struct timespec t; syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t); calls += 2; }
        char c = 'x'; CHECK(write(to[1], &c, 1) == 1 && read(from[0], &c, 1) == 1); calls += 4;
    }
    sum->amount += calls; sum->seconds += now() - start;
    close(to[1]); close(from[0]); waitpid(echo, NULL, 0);
}
struct report { double at, bytes; };   /* the bytes transferred until `at` */
static void tell(int fd, double bytes) { struct report r = {now(), bytes}; CHECK(write(fd, &r, sizeof(r)) == sizeof(r)); }
static void io_loop(int report) {   /* reports after every 4 MiB */
    static char block[4 << 20];
    for (unsigned i = 0; i < sizeof(block); i++) block[i] = (char)(i * 31 + 7);
    double bytes = 0;
    for (;;) {
        int fd = open("/tmp/blockio.dat", O_RDWR | O_CREAT | O_TRUNC, 0600); CHECK(fd >= 0);
        for (int k = 0; k < 16; k++) {
            CHECK(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block) && fsync(fd) == 0); bytes += sizeof(block); tell(report, bytes);
        }
        int drop = open("/proc/sys/vm/drop_caches", O_WRONLY); if (drop >= 0) { CHECK(write(drop, "1", 1) == 1); close(drop); }
        CHECK(lseek(fd, 0, SEEK_SET) == 0);
        ssize_t got; while ((got = read(fd, block, sizeof(block))) > 0) { bytes += got; tell(report, bytes); }
        CHECK(got == 0 && close(fd) == 0);
    }
}
/* The bytes transferred until `at`: a 4 MiB step counts evenly between its two reports. */
static double bytes_at(const struct report* r, int n, double at) {
    if (at <= r[0].at) return r[0].bytes;
    for (int i = 1; i < n; i++) if (at <= r[i].at) return r[i - 1].bytes + (r[i].bytes - r[i - 1].bytes) * (at - r[i - 1].at) / (r[i].at - r[i - 1].at);
    return r[n - 1].bytes;
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    struct sum alone = {0, 0}, busy = {0, 0}, disk_busy = {0, 0}, disk_alone = {0, 0};
    for (int round = 0; round < ROUNDS; round++) {
        syscall_loop(0.75, &alone);
        int reports[2]; CHECK(pipe(reports) == 0);
        pid_t io = fork(); CHECK(io >= 0);
        if (!io) { close(reports[0]); io_loop(reports[1]); _exit(0); }
        close(reports[1]);
        static struct report r[4096]; CHECK(read(reports[0], r, sizeof(r[0])) == sizeof(r[0]));   /* the I/O runs now */
        double from = now(); syscall_loop(1.5, &busy); double until = now();
        while (now() - until < 0.75) { struct timespec t = {0, 50000000}; nanosleep(&t, NULL); }
        double end = now(); kill(io, SIGKILL); int status; CHECK(waitpid(io, &status, 0) == io && WIFSIGNALED(status));
        int n = 1; while (n < 4096 && read(reports[0], &r[n], sizeof(r[0])) == sizeof(r[0])) n++;
        close(reports[0]); CHECK(n > 1);
        disk_busy.amount += bytes_at(r, n, until) - bytes_at(r, n, from); disk_busy.seconds += until - from;
        disk_alone.amount += bytes_at(r, n, end) - bytes_at(r, n, until); disk_alone.seconds += end - until;
    }
    double calls = alone.amount / alone.seconds, beside = busy.amount / busy.seconds;
    double rate = disk_busy.amount / disk_busy.seconds / 1048576, quiet = disk_alone.amount / disk_alone.seconds / 1048576;
    printf("[64] BLOCKIO syscall rate alone: %.0f calls/s (%ld CPUs)\n", calls, cpus);
    printf("[64] BLOCKIO syscall rate during disk I/O: %.0f calls/s (%.0f%% of alone), disk I/O %.1f MiB/s (alone %.1f)\n", beside, 100.0 * beside / calls, rate, quiet);
    printf("[64] BLOCKIO RESULT ratio=%.3f io_mib_s=%.1f io_alone=%.1f\n", beside / calls, rate, quiet);
    unlink("/tmp/blockio.dat");
    printf("[64] BLOCKIO DONE\n");
    return 0;
}
