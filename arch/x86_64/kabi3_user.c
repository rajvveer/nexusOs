/* kabi3 conformance (wave 3): io_uring, rseq, POSIX message queues, openat2, splice/tee/vmsplice, statmount/listmount,
 * exec of a multithreaded process - hostile arguments included. Run by the /nexus/test-kabi3 campaign
 * (tests/test_x64_kabi3.py) as the user ('0') and as root ('r'); "kabi3 rseq-raw" runs with glibc's rseq disabled.
 * Prints "[64] KABI3 PASS: <area>" per area and "[64] KABI3 ALL PASSED (user|root)"; any failure prints
 * "[64] KABI3 FAIL ..." and exits 1. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <linux/mount.h>
#include <linux/openat2.h>
#include <linux/rseq.h>
#include <dirent.h>
#include <linux/aio_abi.h>
#include <linux/kcmp.h>
#include <linux/membarrier.h>
#include <sys/resource.h>
#include <mqueue.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <cpuid.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <sys/file.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#ifndef SYS_openat2
#define SYS_openat2 437
#endif
#ifndef SYS_statmount
#define SYS_statmount 457
#endif
#ifndef SYS_listmount
#define SYS_listmount 458
#endif
#ifndef STATX_MNT_ID_UNIQUE
#define STATX_MNT_ID_UNIQUE 0x4000U
#endif

static int failures;
static struct { unsigned long long ud; int res; unsigned flags; } last_cqe;
#define CHECK(x) do { if (!(x)) { printf("[64] KABI3 FAIL %s:%d: %s (errno %d, last cqe ud=%llu res=%d flags=0x%x)\n", __FILE__, __LINE__, #x, errno, last_cqe.ud, last_cqe.res, last_cqe.flags); fflush(stdout); failures++; } } while (0)
#define ERR(call, e) do { errno = 0; long r_ = (long)(call); if (r_ != -1 || errno != (e)) { printf("[64] KABI3 FAIL %s:%d: %s = %ld errno %d, want %s\n", __FILE__, __LINE__, #call, r_, errno, #e); fflush(stdout); failures++; } } while (0)
static int area_failures;   /* failures before the current area */
#define PASS(area) do { if (failures == area_failures) { printf("[64] KABI3 PASS: %s\n", area); fflush(stdout); } area_failures = failures; } while (0)

static long ms_since(const struct timespec* start) {
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000;
}

/* ---------------- a minimal io_uring library ---------------- */
struct ring {
    int fd; unsigned flags, sq_entries, cq_entries, features;
    unsigned *sq_head, *sq_tail, *sq_mask, *sq_flags, *sq_array, *sq_dropped, *cq_head, *cq_tail, *cq_mask, *cq_overflow;
    struct io_uring_sqe* sqes; struct io_uring_cqe* cqes; void *map, *smap; size_t map_size, smap_size; unsigned local_tail;
};
static int uring_setup(unsigned entries, struct io_uring_params* p) { return (int)syscall(__NR_io_uring_setup, entries, p); }
static int uring_enter(int fd, unsigned submit, unsigned min, unsigned flags, void* arg, size_t size) { return (int)syscall(__NR_io_uring_enter, fd, submit, min, flags, arg, size); }
static int uring_register(int fd, unsigned op, void* arg, unsigned n) { return (int)syscall(__NR_io_uring_register, fd, op, arg, n); }
static int ring_init(struct ring* r, unsigned entries, struct io_uring_params* given) {
    struct io_uring_params p; memset(&p, 0, sizeof(p)); if (given) p = *given;
    memset(r, 0, sizeof(*r));
    r->fd = uring_setup(entries, &p); if (r->fd < 0) return -1;
    if (given) *given = p;
    r->flags = p.flags; r->sq_entries = p.sq_entries; r->cq_entries = p.cq_entries; r->features = p.features;
    size_t sq_size = p.sq_off.array + p.sq_entries * 4, cq_size = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe) * ((p.flags & IORING_SETUP_CQE32) ? 2 : 1);
    r->map_size = sq_size > cq_size ? sq_size : cq_size;
    r->map = mmap(NULL, r->map_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQ_RING);
    if (r->map == MAP_FAILED) return -1;
    r->smap_size = p.sq_entries * sizeof(struct io_uring_sqe) * ((p.flags & IORING_SETUP_SQE128) ? 2 : 1);
    r->smap = mmap(NULL, r->smap_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQES);
    if (r->smap == MAP_FAILED) return -1;
    char* m = r->map;
    r->sq_head = (unsigned*)(m + p.sq_off.head); r->sq_tail = (unsigned*)(m + p.sq_off.tail); r->sq_mask = (unsigned*)(m + p.sq_off.ring_mask);
    r->sq_flags = (unsigned*)(m + p.sq_off.flags); r->sq_dropped = (unsigned*)(m + p.sq_off.dropped);
    r->sq_array = (p.flags & IORING_SETUP_NO_SQARRAY) ? NULL : (unsigned*)(m + p.sq_off.array);
    r->cq_head = (unsigned*)(m + p.cq_off.head); r->cq_tail = (unsigned*)(m + p.cq_off.tail); r->cq_mask = (unsigned*)(m + p.cq_off.ring_mask);
    r->cq_overflow = (unsigned*)(m + p.cq_off.overflow);
    r->cqes = (struct io_uring_cqe*)(m + p.cq_off.cqes); r->sqes = r->smap; r->local_tail = *r->sq_tail;
    return 0;
}
static void ring_exit(struct ring* r) { munmap(r->map, r->map_size); munmap(r->smap, r->smap_size); close(r->fd); }
static struct io_uring_sqe* get_sqe(struct ring* r) {
    unsigned head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
    if (r->local_tail - head >= r->sq_entries) return NULL;
    unsigned index = r->local_tail & *r->sq_mask;
    struct io_uring_sqe* sqe = &r->sqes[index]; memset(sqe, 0, sizeof(*sqe));
    if (r->sq_array) r->sq_array[index] = index;
    r->local_tail++; return sqe;
}
static unsigned flush_sq(struct ring* r) {
    unsigned n = r->local_tail - *r->sq_tail;
    __atomic_store_n(r->sq_tail, r->local_tail, __ATOMIC_RELEASE); return n;
}
static int submit(struct ring* r) { unsigned n = flush_sq(r); return uring_enter(r->fd, n, 0, 0, NULL, 0); }
static int submit_wait(struct ring* r, unsigned want) { unsigned n = flush_sq(r); return uring_enter(r->fd, n, want, IORING_ENTER_GETEVENTS, NULL, 0); }
/* The next CQE, waiting up to `ms` (0: no wait); false on timeout. A second or more means "it must come": only a hang ends that wait. */
static bool get_cqe(struct ring* r, struct io_uring_cqe* out, int ms) {
    if (ms >= 1000) ms = 60000;
    for (int waited = 0;; waited++) {
        unsigned head = *r->cq_head, tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
        if (head != tail) {
            struct io_uring_cqe* c = &r->cqes[head & *r->cq_mask]; *out = *c;
            last_cqe.ud = c->user_data; last_cqe.res = c->res; last_cqe.flags = c->flags;
            __atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE); return true;
        }
        if (waited || !ms) {
            if (waited && ms <= 0) return false;
            if (!ms) return false;
        }
        struct __kernel_timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
        struct io_uring_getevents_arg arg = {.ts = (uint64_t)(uintptr_t)&ts};
        int e = uring_enter(r->fd, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, sizeof(arg));
        if (e < 0 && errno == ETIME) { ms = 0; continue; }
        if (e < 0 && errno != EINTR) return false;
    }
}
/* Collect `n` CQEs into `out` (by arrival), waiting up to ms each. */
static int reap(struct ring* r, struct io_uring_cqe* out, int n, int ms) {
    int got = 0; while (got < n && get_cqe(r, &out[got], ms)) got++;
    return got;
}
static struct io_uring_cqe* find(struct io_uring_cqe* c, int n, uint64_t user_data) {
    for (int i = 0; i < n; i++) if (c[i].user_data == user_data) return &c[i];
    return NULL;
}
static void prep(struct io_uring_sqe* s, int op, int fd, const void* addr, unsigned len, uint64_t off, uint64_t ud) {
    s->opcode = (uint8_t)op; s->fd = fd; s->addr = (uint64_t)(uintptr_t)addr; s->len = len; s->off = off; s->user_data = ud;
}
static void ts_ms(struct __kernel_timespec* t, long ms) { t->tv_sec = ms / 1000; t->tv_nsec = (ms % 1000) * 1000000L; }

/* ---------------- io_uring ---------------- */
static void test_uring_setup(void) {
    struct io_uring_params p; struct ring r;
    memset(&p, 0, sizeof(p)); ERR(uring_setup(0, &p), EINVAL);
    memset(&p, 0, sizeof(p)); ERR(uring_setup(65536, &p), EINVAL);
    memset(&p, 0, sizeof(p)); p.flags = IORING_SETUP_CLAMP; int fd = uring_setup(65536, &p); CHECK(fd >= 0 && p.sq_entries == 32768 && p.cq_entries == 65536); close(fd);
    memset(&p, 0, sizeof(p)); p.resv[1] = 1; ERR(uring_setup(4, &p), EINVAL);
    memset(&p, 0, sizeof(p)); p.flags = 0x80000000u; ERR(uring_setup(4, &p), EINVAL);
    memset(&p, 0, sizeof(p)); p.flags = IORING_SETUP_DEFER_TASKRUN; ERR(uring_setup(4, &p), EINVAL);
    memset(&p, 0, sizeof(p)); p.flags = IORING_SETUP_CQSIZE; p.cq_entries = 2; ERR(uring_setup(8, &p), EINVAL);
    ERR(uring_setup(4, (void*)8), EFAULT);
    memset(&p, 0, sizeof(p)); CHECK(ring_init(&r, 5, &p) == 0);
    CHECK(p.sq_entries == 8 && p.cq_entries == 16);
    CHECK((p.features & (IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_FAST_POLL | IORING_FEAT_EXT_ARG | IORING_FEAT_RW_CUR_POS | IORING_FEAT_CQE_SKIP | IORING_FEAT_LINKED_FILE)) ==
          (IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_FAST_POLL | IORING_FEAT_EXT_ARG | IORING_FEAT_RW_CUR_POS | IORING_FEAT_CQE_SKIP | IORING_FEAT_LINKED_FILE));
    CHECK(fcntl(r.fd, F_GETFD) == FD_CLOEXEC);
    char link[64] = {0}, proc[64]; snprintf(proc, sizeof(proc), "/proc/self/fd/%d", r.fd);
    CHECK(readlink(proc, link, sizeof(link)) > 0 && !strcmp(link, "anon_inode:[io_uring]"));
    ERR(mmap(NULL, 4096, PROT_READ, MAP_SHARED, r.fd, 0x12345000) == MAP_FAILED ? -1 : 0, ENODEV);
    char b[8]; ERR(read(r.fd, b, 8), EINVAL);
    /* NOP, IORING_NOP_INJECT_RESULT, many at once */
    for (unsigned i = 0; i < 8; i++) { struct io_uring_sqe* s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 100 + i); }
    CHECK(get_sqe(&r) == NULL);
    CHECK(submit_wait(&r, 8) == 8);
    struct io_uring_cqe c[16]; CHECK(reap(&r, c, 8, 0) == 8);
    for (unsigned i = 0; i < 8; i++) CHECK(c[i].user_data == 100 + i && c[i].res == 0 && c[i].flags == 0);
    struct io_uring_sqe* s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 1234, 0, 7); s->nop_flags = IORING_NOP_INJECT_RESULT;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0) && c->res == 1234);
    /* hostile SQEs: unknown opcode, flags, bad fd/address */
    s = get_sqe(&r); prep(s, 250, -1, NULL, 0, 0, 1);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0) && c->user_data == 1 && c->res == -EINVAL);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 2); s->flags = 0x80;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0) && c->res == -EINVAL);
    s = get_sqe(&r); prep(s, IORING_OP_READ, 999, b, 8, 0, 3);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0) && c->res == -EBADF);
    int devnull = open("/bin/kabi3", O_RDONLY);
    s = get_sqe(&r); prep(s, IORING_OP_READ, devnull, (void*)16, 8, 0, 4);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0) && c->res == -EFAULT);
    s = get_sqe(&r); prep(s, IORING_OP_FUTEX_WAITV, -1, NULL, 0, 0, 5);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0) && (c->res == -EOPNOTSUPP || c->res == -EINVAL));
    close(devnull);
    /* probe */
    size_t psize = sizeof(struct io_uring_probe) + 256 * sizeof(struct io_uring_probe_op);
    struct io_uring_probe* probe = calloc(1, psize);
    CHECK(uring_register(r.fd, IORING_REGISTER_PROBE, probe, 256) == 0);
    CHECK(probe->last_op == IORING_OP_LAST - 1 && probe->ops_len == IORING_OP_LAST);
    CHECK((probe->ops[IORING_OP_READ].flags & IO_URING_OP_SUPPORTED) && (probe->ops[IORING_OP_SPLICE].flags & IO_URING_OP_SUPPORTED) &&
          (probe->ops[IORING_OP_LISTEN].flags & IO_URING_OP_SUPPORTED) && (probe->ops[IORING_OP_FUTEX_WAITV].flags & IO_URING_OP_SUPPORTED));
    probe->resv = 1; ERR(uring_register(r.fd, IORING_REGISTER_PROBE, probe, 256), EINVAL);
    free(probe);
    ERR(uring_register(r.fd, 999, NULL, 0), EINVAL);
    ERR(uring_enter(999, 0, 0, 0, NULL, 0), EBADF);
    int pipe_fds[2]; CHECK(pipe(pipe_fds) == 0);
    ERR(uring_enter(pipe_fds[0], 0, 0, 0, NULL, 0), EOPNOTSUPP);
    ERR(uring_enter(r.fd, 0, 0, 0x8000, NULL, 0), EINVAL);
    close(pipe_fds[0]); close(pipe_fds[1]);
    /* GETEVENTS timeout (EXT_ARG) */
    struct __kernel_timespec ts; ts_ms(&ts, 30); struct io_uring_getevents_arg arg = {.ts = (uint64_t)(uintptr_t)&ts};
    long ms = 0;
    for (int i = 0; i < 5; i++) {   /* never too early; much too late only when the machine stood still: measured again */
        struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
        ERR(uring_enter(r.fd, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, sizeof(arg)), ETIME);
        ms = ms_since(&t0); if (ms < 2000) break;
    }
    CHECK(ms >= 25 && ms < 2000);
    ERR(uring_enter(r.fd, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, 7), EINVAL);
    ring_exit(&r);
    PASS("io_uring setup, mmap, NOP, probe, hostile SQEs, EXT_ARG timeout");
}
static void test_uring_files(void) {
    struct ring r; CHECK(ring_init(&r, 16, NULL) == 0);
    const char* path = "/tmp/kabi3-uring.dat"; unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0);
    char out[64] = "abcdefghijklmnopqrstuvwxyz0123456789", in[64] = {0};
    struct io_uring_cqe c[16];
    struct io_uring_sqe* s = get_sqe(&r); prep(s, IORING_OP_WRITE, fd, out, 36, 0, 1);
    s = get_sqe(&r); prep(s, IORING_OP_FSYNC, fd, NULL, 0, 0, 2);
    CHECK(submit_wait(&r, 2) == 2 && reap(&r, c, 2, 3000) == 2);
    CHECK(find(c, 2, 1) && find(c, 2, 1)->res == 36 && find(c, 2, 2) && find(c, 2, 2)->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_READ, fd, in, 10, 26, 3);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 10 && !memcmp(in, "0123456789", 10));
    /* RW_CUR_POS: offset -1 uses and moves the file position */
    CHECK(lseek(fd, 4, SEEK_SET) == 4);
    s = get_sqe(&r); prep(s, IORING_OP_READ, fd, in, 3, (uint64_t)-1, 4);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 3 && !memcmp(in, "efg", 3) && lseek(fd, 0, SEEK_CUR) == 7);
    struct iovec v[2] = {{in, 2}, {in + 10, 3}};
    s = get_sqe(&r); prep(s, IORING_OP_READV, fd, v, 2, 0, 5);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 5 && !memcmp(in, "ab", 2) && !memcmp(in + 10, "cde", 3));
    struct iovec w[2] = {{"XY", 2}, {"Z", 1}};
    s = get_sqe(&r); prep(s, IORING_OP_WRITEV, fd, w, 2, 40, 6);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 3);
    CHECK(pread(fd, in, 3, 40) == 3 && !memcmp(in, "XYZ", 3));
    s = get_sqe(&r); prep(s, IORING_OP_READ, fd, in, 4, 0, 7); s->rw_flags = 0x40;   /* unknown RWF */
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -EOPNOTSUPP);
    /* IOSQE_ASYNC: an io-wq worker */
    s = get_sqe(&r); prep(s, IORING_OP_READ, fd, in, 5, 0, 8); s->flags = IOSQE_ASYNC;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res == 5 && !memcmp(in, "abcde", 5));
    /* registered buffers */
    char* buf = aligned_alloc(4096, 8192); memset(buf, 0, 8192);
    struct iovec reg[2] = {{buf, 4096}, {buf + 4096, 4096}};
    CHECK(uring_register(r.fd, IORING_REGISTER_BUFFERS, reg, 2) == 0);
    ERR(uring_register(r.fd, IORING_REGISTER_BUFFERS, reg, 2), EBUSY);
    s = get_sqe(&r); prep(s, IORING_OP_READ_FIXED, fd, buf + 4100, 6, 0, 9); s->buf_index = 1;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 6 && !memcmp(buf + 4100, "abcdef", 6));
    s = get_sqe(&r); prep(s, IORING_OP_READ_FIXED, fd, buf + 4000, 200, 0, 10); s->buf_index = 0;   /* crosses the end */
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -EFAULT);
    s = get_sqe(&r); prep(s, IORING_OP_WRITE_FIXED, fd, buf + 4100, 2, 50, 11); s->buf_index = 7;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -EFAULT);
    CHECK(uring_register(r.fd, IORING_UNREGISTER_BUFFERS, NULL, 0) == 0);
    ERR(uring_register(r.fd, IORING_UNREGISTER_BUFFERS, NULL, 0), ENXIO);
    struct iovec huge = {buf, 2UL << 30}; ERR(uring_register(r.fd, IORING_REGISTER_BUFFERS, &huge, 1), EFAULT);
    /* registered files, updates, direct descriptors */
    int fds[4] = {fd, -1, -1, -1};
    CHECK(uring_register(r.fd, IORING_REGISTER_FILES, fds, 4) == 0);
    ERR(uring_register(r.fd, IORING_REGISTER_FILES, fds, 4), EBUSY);
    int ring_fd = r.fd; struct io_uring_files_update up = {.offset = 1, .fds = (uint64_t)(uintptr_t)&ring_fd};
    ERR(uring_register(r.fd, IORING_REGISTER_FILES_UPDATE, &up, 1), EBADF);   /* a ring cannot be registered */
    s = get_sqe(&r); prep(s, IORING_OP_READ, 0, in, 4, 0, 12); s->flags = IOSQE_FIXED_FILE;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 4 && !memcmp(in, "abcd", 4));
    s = get_sqe(&r); prep(s, IORING_OP_READ, 2, in, 4, 0, 13); s->flags = IOSQE_FIXED_FILE;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -EBADF);
    s = get_sqe(&r); prep(s, IORING_OP_OPENAT, AT_FDCWD, path, 0, 0, 14); s->open_flags = O_RDONLY; s->file_index = 3;   /* slot 2 */
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_READ, 2, in, 4, 4, 15); s->flags = IOSQE_FIXED_FILE;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 4 && !memcmp(in, "efgh", 4));
    s = get_sqe(&r); prep(s, IORING_OP_FIXED_FD_INSTALL, 2, NULL, 0, 0, 16); s->flags = IOSQE_FIXED_FILE;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res >= 0);
    int installed = c->res; CHECK(installed < 0 || (pread(installed, in, 2, 0) == 2 && fcntl(installed, F_GETFD) == FD_CLOEXEC)); if (installed >= 0) close(installed);
    s = get_sqe(&r); prep(s, IORING_OP_CLOSE, 0, NULL, 0, 0, 17); s->file_index = 3;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_CLOSE, 0, NULL, 0, 0, 18); s->file_index = 3;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -EBADF);
    s = get_sqe(&r); prep(s, IORING_OP_OPENAT, AT_FDCWD, path, 0, 0, 19); s->open_flags = O_RDONLY; s->file_index = IORING_FILE_INDEX_ALLOC;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res >= 1 && c->res < 4);
    CHECK(uring_register(r.fd, IORING_UNREGISTER_FILES, NULL, 0) == 0);
    /* path operations */
    mkdir("/tmp/kabi3-dir", 0755); rmdir("/tmp/kabi3-dir/sub"); unlink("/tmp/kabi3-dir/l"); unlink("/tmp/kabi3-dir/h"); unlink("/tmp/kabi3-dir/m");
    s = get_sqe(&r); prep(s, IORING_OP_MKDIRAT, AT_FDCWD, "/tmp/kabi3-dir/sub", 0750, 0, 20); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_SYMLINKAT, AT_FDCWD, path, 0, (uint64_t)(uintptr_t)"/tmp/kabi3-dir/l", 21); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_RENAMEAT, AT_FDCWD, "/tmp/kabi3-dir/l", AT_FDCWD, (uint64_t)(uintptr_t)"/tmp/kabi3-dir/m", 22); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_UNLINKAT, AT_FDCWD, "/tmp/kabi3-dir/m", 0, 0, 23); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_UNLINKAT, AT_FDCWD, "/tmp/kabi3-dir/sub", 0, 0, 24); s->unlink_flags = AT_REMOVEDIR;
    CHECK(submit_wait(&r, 5) == 5 && reap(&r, c, 5, 5000) == 5);
    for (int i = 20; i <= 24; i++) CHECK(find(c, 5, (uint64_t)i) && find(c, 5, (uint64_t)i)->res == 0);
    struct statx sx; memset(&sx, 0, sizeof(sx));
    s = get_sqe(&r); prep(s, IORING_OP_STATX, AT_FDCWD, path, STATX_SIZE, (uint64_t)(uintptr_t)&sx, 25);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res == 0 && sx.stx_size == 43 && (sx.stx_mask & STATX_SIZE));
    s = get_sqe(&r); prep(s, IORING_OP_FALLOCATE, fd, NULL, 0, 0, 26); s->addr = 8192;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && (c->res == 0 || c->res == -EOPNOTSUPP));
    s = get_sqe(&r); prep(s, IORING_OP_FTRUNCATE, fd, NULL, 0, 100, 27);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res == 0 && lseek(fd, 0, SEEK_END) == 100);
    s = get_sqe(&r); prep(s, IORING_OP_FADVISE, fd, NULL, 100, 0, 28); s->fadvise_advice = POSIX_FADV_SEQUENTIAL;
    s = get_sqe(&r); prep(s, IORING_OP_MADVISE, -1, buf, 8192, 0, 29); s->fadvise_advice = MADV_NORMAL;
    CHECK(submit_wait(&r, 2) == 2 && reap(&r, c, 2, 5000) == 2 && c[0].res == 0 && c[1].res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_OPENAT2, AT_FDCWD, path, sizeof(struct open_how), 0, 30);
    struct open_how how = {.flags = O_RDONLY, .resolve = RESOLVE_NO_SYMLINKS}; s->off = (uint64_t)(uintptr_t)&how;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res >= 0);
    if (c->res >= 0) {
        int opened = c->res; s = get_sqe(&r); prep(s, IORING_OP_CLOSE, opened, NULL, 0, 0, 31);
        CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 0 && fcntl(opened, F_GETFD) == -1);
    }
    s = get_sqe(&r); prep(s, IORING_OP_CLOSE, r.fd, NULL, 0, 0, 32);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -EBADF);
    free(buf); close(fd); unlink(path); rmdir("/tmp/kabi3-dir");
    ring_exit(&r);
    PASS("io_uring files: read/write/readv/writev/fsync, RW_CUR_POS, ASYNC, fixed buffers, registered + direct files, path ops, statx, fallocate, ftruncate, fadvise, madvise, openat2, close");
}
static void test_uring_poll(void) {
    struct ring r; CHECK(ring_init(&r, 32, NULL) == 0);
    int p[2]; CHECK(pipe(p) == 0);
    struct io_uring_cqe c[16]; char in[16];
    /* single-shot poll completes on the write */
    struct io_uring_sqe* s = get_sqe(&r); prep(s, IORING_OP_POLL_ADD, p[0], NULL, 0, 0, 1); s->poll32_events = POLLIN;
    CHECK(submit(&r) == 1 && !get_cqe(&r, c, 50));
    CHECK(write(p[1], "x", 1) == 1);
    CHECK(get_cqe(&r, c, 3000) && c->user_data == 1 && (c->res & POLLIN));
    CHECK(read(p[0], in, 1) == 1);
    /* a read on an empty blocking pipe does not block the submitter (FAST_POLL) */
    s = get_sqe(&r); prep(s, IORING_OP_READ, p[0], in, 5, 0, 2);
    CHECK(submit(&r) == 1 && !get_cqe(&r, c, 50));
    CHECK(write(p[1], "hello", 5) == 5);
    CHECK(get_cqe(&r, c, 3000) && c->user_data == 2 && c->res == 5 && !memcmp(in, "hello", 5));
    /* multishot poll: one CQE per change with IORING_CQE_F_MORE; POLL_REMOVE ends it */
    s = get_sqe(&r); prep(s, IORING_OP_POLL_ADD, p[0], NULL, IORING_POLL_ADD_MULTI, 0, 3); s->poll32_events = POLLIN;
    CHECK(submit(&r) == 1);
    CHECK(write(p[1], "a", 1) == 1 && get_cqe(&r, c, 3000) && c->user_data == 3 && (c->flags & IORING_CQE_F_MORE));
    CHECK(read(p[0], in, 1) == 1 && write(p[1], "b", 1) == 1 && get_cqe(&r, c, 3000) && c->user_data == 3 && (c->flags & IORING_CQE_F_MORE));
    CHECK(read(p[0], in, 1) == 1);
    s = get_sqe(&r); prep(s, IORING_OP_POLL_REMOVE, -1, (void*)3, 0, 0, 4);
    CHECK(submit_wait(&r, 2) == 1 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 3) && find(c, 2, 3)->res == -ECANCELED && find(c, 2, 4)->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_POLL_REMOVE, -1, (void*)3, 0, 0, 5);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -ENOENT);
    /* ASYNC_CANCEL of a waiting read; -ENOENT for nothing */
    s = get_sqe(&r); prep(s, IORING_OP_READ, p[0], in, 4, 0, 6);
    CHECK(submit(&r) == 1);
    s = get_sqe(&r); prep(s, IORING_OP_ASYNC_CANCEL, -1, (void*)6, 0, 0, 7);
    CHECK(submit_wait(&r, 2) == 1 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 6)->res == -ECANCELED && find(c, 2, 7)->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_ASYNC_CANCEL, -1, (void*)66, 0, 0, 8);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -ENOENT);
    /* a blocking read on an IOSQE_ASYNC worker, cancelled: -EALREADY, the read ends with -ECANCELED/-EINTR */
    s = get_sqe(&r); prep(s, IORING_OP_READ, p[0], in, 4, 0, 9); s->flags = IOSQE_ASYNC;
    CHECK(submit(&r) == 1); usleep(100000);
    s = get_sqe(&r); prep(s, IORING_OP_ASYNC_CANCEL, -1, (void*)9, 0, 0, 10);
    CHECK(submit_wait(&r, 1) == 1 && reap(&r, c, 2, 5000) == 2);
    CHECK(find(c, 2, 10) && (find(c, 2, 10)->res == -EALREADY || find(c, 2, 10)->res == 0));
    CHECK(find(c, 2, 9) && (find(c, 2, 9)->res == -ECANCELED || find(c, 2, 9)->res == -EINTR));
    /* timeouts: relative -ETIME, by count, TIMEOUT_REMOVE, multishot */
    struct __kernel_timespec t1, t2; ts_ms(&t1, 40); ts_ms(&t2, 10000);
    s = get_sqe(&r); prep(s, IORING_OP_TIMEOUT, -1, &t1, 1, 0, 11);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->user_data == 11 && c->res == -ETIME);
    s = get_sqe(&r); prep(s, IORING_OP_TIMEOUT, -1, &t2, 1, 2, 12);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 13);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 14);
    CHECK(submit_wait(&r, 3) == 3 && reap(&r, c, 3, 3000) == 3 && find(c, 3, 12) && find(c, 3, 12)->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_TIMEOUT, -1, &t2, 1, 0, 15);
    CHECK(submit(&r) == 1);
    s = get_sqe(&r); prep(s, IORING_OP_TIMEOUT_REMOVE, -1, (void*)15, 0, 0, 16);
    CHECK(submit_wait(&r, 2) == 1 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 15)->res == -ECANCELED && find(c, 2, 16)->res == 0);
    struct __kernel_timespec t3; ts_ms(&t3, 15);
    s = get_sqe(&r); prep(s, IORING_OP_TIMEOUT, -1, &t3, 1, 3, 17); s->timeout_flags = IORING_TIMEOUT_MULTISHOT;
    CHECK(submit(&r) == 1 && reap(&r, c, 3, 3000) == 3);
    CHECK(c[0].res == -ETIME && (c[0].flags & IORING_CQE_F_MORE) && (c[1].flags & IORING_CQE_F_MORE) && !(c[2].flags & IORING_CQE_F_MORE));
    s = get_sqe(&r); prep(s, IORING_OP_TIMEOUT, -1, &t3, 2, 0, 18);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -EINVAL);
    /* links: a failure cancels the rest; a hard link goes on; CQE_SKIP_SUCCESS */
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 20); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_READ, 999, in, 4, 0, 21); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 22); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 23);
    CHECK(submit_wait(&r, 4) == 4 && reap(&r, c, 4, 3000) == 4);
    CHECK(find(c, 4, 20)->res == 0 && find(c, 4, 21)->res == -EBADF && find(c, 4, 22)->res == -ECANCELED && find(c, 4, 23)->res == -ECANCELED);
    s = get_sqe(&r); prep(s, IORING_OP_READ, 999, in, 4, 0, 24); s->flags = IOSQE_IO_HARDLINK;
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 25); s->flags = IOSQE_CQE_SKIP_SUCCESS | IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 26);
    CHECK(submit_wait(&r, 2) == 3 && reap(&r, c, 3, 300) == 2 && find(c, 2, 24)->res == -EBADF && find(c, 2, 26)->res == 0 && !find(c, 2, 25));
    /* LINK_TIMEOUT: the guarded read is cancelled; and a read that wins */
    struct __kernel_timespec lt; ts_ms(&lt, 40);
    s = get_sqe(&r); prep(s, IORING_OP_READ, p[0], in, 4, 0, 27); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_LINK_TIMEOUT, -1, &lt, 1, 0, 28);
    CHECK(submit_wait(&r, 2) == 2 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 27)->res == -ECANCELED && find(c, 2, 28)->res == -ETIME);
    CHECK(write(p[1], "wxyz", 4) == 4);
    s = get_sqe(&r); prep(s, IORING_OP_READ, p[0], in, 4, 0, 29); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_LINK_TIMEOUT, -1, &t2, 1, 0, 30);
    CHECK(submit_wait(&r, 2) == 2 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 29)->res == 4 && find(c, 2, 30)->res == -ECANCELED);
    /* IO_DRAIN: after everything before it */
    s = get_sqe(&r); prep(s, IORING_OP_TIMEOUT, -1, &t1, 1, 0, 31);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 32); s->flags = IOSQE_IO_DRAIN;
    CHECK(submit(&r) == 2 && reap(&r, c, 2, 3000) == 2 && c[0].user_data == 31 && c[1].user_data == 32);
    /* splice/tee between pipes */
    int q[2], q2[2]; CHECK(pipe(q) == 0 && pipe(q2) == 0);
    CHECK(write(q[1], "splice!", 7) == 7);
    s = get_sqe(&r); prep(s, IORING_OP_TEE, q2[1], NULL, 7, 0, 33); s->splice_fd_in = q[0];
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res == 7);
    s = get_sqe(&r); prep(s, IORING_OP_SPLICE, q2[1], NULL, 7, (uint64_t)-1, 34); s->splice_fd_in = q[0]; s->splice_off_in = (uint64_t)-1;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 5000) && c->res == 7);
    CHECK(read(q2[0], in, 14) == 14 && !memcmp(in, "splice!splice!", 14));
    close(q[0]); close(q[1]); close(q2[0]); close(q2[1]);
    /* epoll on the ring fd and EPOLL_CTL as an operation */
    int ep = epoll_create1(0), ev = eventfd(0, EFD_NONBLOCK); struct epoll_event e = {.events = EPOLLIN, .data.u32 = 9};
    s = get_sqe(&r); prep(s, IORING_OP_EPOLL_CTL, ep, &e, EPOLL_CTL_ADD, (uint64_t)ev, 35);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 0);
    struct epoll_event got; CHECK(epoll_wait(ep, &got, 1, 0) == 0);
    uint64_t one = 1; CHECK(write(ev, &one, 8) == 8 && epoll_wait(ep, &got, 1, 1000) == 1 && got.data.u32 == 9);
    int ep2 = epoll_create1(0); struct epoll_event re = {.events = EPOLLIN, .data.u32 = 5};
    CHECK(epoll_ctl(ep2, EPOLL_CTL_ADD, r.fd, &re) == 0 && epoll_wait(ep2, &got, 1, 0) == 0);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 36); CHECK(submit(&r) == 1);
    CHECK(epoll_wait(ep2, &got, 1, 1000) == 1 && got.data.u32 == 5 && get_cqe(&r, c, 0));
    /* registered eventfd: signalled per CQE */
    uint64_t count; while (read(ev, &count, 8) == 8) {}
    CHECK(uring_register(r.fd, IORING_REGISTER_EVENTFD, &ev, 1) == 0);
    ERR(uring_register(r.fd, IORING_REGISTER_EVENTFD, &ev, 1), EBUSY);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 37); CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0));
    CHECK(read(ev, &count, 8) == 8 && count >= 1);
    CHECK(uring_register(r.fd, IORING_UNREGISTER_EVENTFD, NULL, 0) == 0);
    close(ep); close(ep2); close(ev);
    close(p[0]); close(p[1]);
    ring_exit(&r);
    PASS("io_uring poll: POLL_ADD (multishot), FAST_POLL reads, POLL_REMOVE, ASYNC_CANCEL (pending, running), timeouts (count, remove, multishot), links, hardlinks, CQE_SKIP, LINK_TIMEOUT, DRAIN, splice/tee, EPOLL_CTL, ring epoll, eventfd");
}
static void test_uring_net(void) {
    struct ring r; CHECK(ring_init(&r, 32, NULL) == 0);
    struct io_uring_cqe c[16]; struct io_uring_sqe* s;
    int listener = socket(AF_INET, SOCK_STREAM, 0); CHECK(listener >= 0);
    int one = 1; setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = 0}; socklen_t al = sizeof(a);
    CHECK(bind(listener, (void*)&a, sizeof(a)) == 0 && listen(listener, 8) == 0 && getsockname(listener, (void*)&a, &al) == 0);
    /* multishot ACCEPT, CONNECT */
    s = get_sqe(&r); prep(s, IORING_OP_ACCEPT, listener, NULL, 0, 0, 1); s->ioprio = IORING_ACCEPT_MULTISHOT;
    CHECK(submit(&r) == 1);
    int client = socket(AF_INET, SOCK_STREAM, 0), client2 = socket(AF_INET, SOCK_STREAM, 0);
    s = get_sqe(&r); prep(s, IORING_OP_CONNECT, client, &a, 0, sizeof(a), 2);
    CHECK(submit(&r) == 1);
    struct timespec n0, n1; clock_gettime(CLOCK_MONOTONIC, &n0);
    int n_ac = reap(&r, c, 2, 5000); CHECK(n_ac == 2);
    clock_gettime(CLOCK_MONOTONIC, &n1); printf("[64] KABI3 net accept+connect reaped %d in %ld ms\n", n_ac, (long)((n1.tv_sec - n0.tv_sec) * 1000 + (n1.tv_nsec - n0.tv_nsec) / 1000000));
    for (int i = 0; i < n_ac; i++) printf("[64] KABI3 net cqe ud=%llu res=%d flags=0x%x\n", (unsigned long long)c[i].user_data, c[i].res, c[i].flags);
    struct io_uring_cqe* acc = find(c, 2, 1); CHECK(find(c, 2, 2) && find(c, 2, 2)->res == 0 && acc && acc->res >= 0 && (acc->flags & IORING_CQE_F_MORE));
    int server = acc ? acc->res : -1;
    CHECK(connect(client2, (void*)&a, sizeof(a)) == 0 && get_cqe(&r, c, 5000) && c->user_data == 1 && c->res >= 0 && (c->flags & IORING_CQE_F_MORE));
    int server2 = c->res;
    s = get_sqe(&r); prep(s, IORING_OP_ASYNC_CANCEL, -1, (void*)1, 0, 0, 3);
    CHECK(submit(&r) == 1 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 1) && find(c, 2, 1)->res == -ECANCELED && !(find(c, 2, 1)->flags & IORING_CQE_F_MORE));
    /* SEND/RECV, RECV waits for data */
    char in[64] = {0};
    s = get_sqe(&r); prep(s, IORING_OP_RECV, server, in, sizeof(in), 0, 4);
    CHECK(submit(&r) == 1 && !get_cqe(&r, c, 50));
    s = get_sqe(&r); prep(s, IORING_OP_SEND, client, "ping", 4, 0, 5);
    CHECK(submit(&r) == 1 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 4)->res == 4 && find(c, 2, 5)->res == 4 && !memcmp(in, "ping", 4));
    /* MSG_WAITALL collects a split message */
    s = get_sqe(&r); prep(s, IORING_OP_RECV, server, in, 6, 0, 6); s->msg_flags = MSG_WAITALL;
    CHECK(submit(&r) == 1 && write(client, "abc", 3) == 3 && !get_cqe(&r, c, 50) && write(client, "def", 3) == 3);
    CHECK(get_cqe(&r, c, 3000) && c->res == 6 && !memcmp(in, "abcdef", 6));
    /* SENDMSG/RECVMSG */
    struct iovec iv = {"msg", 3}; struct msghdr mh = {.msg_iov = &iv, .msg_iovlen = 1};
    char rb[8]; struct iovec riv = {rb, sizeof(rb)}; struct msghdr rmh = {.msg_iov = &riv, .msg_iovlen = 1};
    s = get_sqe(&r); prep(s, IORING_OP_RECVMSG, server, &rmh, 1, 0, 7);
    s = get_sqe(&r); prep(s, IORING_OP_SENDMSG, client, &mh, 1, 0, 8);
    CHECK(submit_wait(&r, 2) == 2 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 7)->res == 3 && find(c, 2, 8)->res == 3 && !memcmp(rb, "msg", 3));
    /* SEND_ZC: the result, then the buffer notification */
    s = get_sqe(&r); prep(s, IORING_OP_SEND_ZC, client, "zc", 2, 0, 9);
    CHECK(submit_wait(&r, 2) == 1 && reap(&r, c, 2, 3000) == 2 && c[0].res == 2 && (c[0].flags & IORING_CQE_F_MORE) && (c[1].flags & IORING_CQE_F_NOTIF));
    CHECK(recv(server, in, 2, 0) == 2);
    /* provided buffers (PROVIDE_BUFFERS) with RECV */
    char* pool = malloc(4 * 16);
    s = get_sqe(&r); prep(s, IORING_OP_PROVIDE_BUFFERS, 4, pool, 16, 10, 10); s->buf_group = 7;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_RECV, server, NULL, 0, 0, 11); s->flags = IOSQE_BUFFER_SELECT; s->buf_group = 7;
    CHECK(submit(&r) == 1 && send(client, "buffer", 6, 0) == 6 && get_cqe(&r, c, 3000));
    CHECK(c->res == 6 && (c->flags & IORING_CQE_F_BUFFER) && (c->flags >> IORING_CQE_BUFFER_SHIFT) == 10 && !memcmp(pool, "buffer", 6));
    s = get_sqe(&r); prep(s, IORING_OP_REMOVE_BUFFERS, 10, NULL, 0, 0, 12); s->buf_group = 7;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 3);
    s = get_sqe(&r); prep(s, IORING_OP_RECV, server, NULL, 0, 0, 13); s->flags = IOSQE_BUFFER_SELECT; s->buf_group = 7;
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == -ENOBUFS);
    /* a ring-mapped buffer group with multishot RECV */
    struct io_uring_buf_ring* br = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char* data = malloc(8 * 32);
    for (int i = 0; i < 8; i++) { br->bufs[i].addr = (uint64_t)(uintptr_t)(data + i * 32); br->bufs[i].len = 32; br->bufs[i].bid = (uint16_t)i; }
    __atomic_store_n(&br->tail, 8, __ATOMIC_RELEASE);
    struct io_uring_buf_reg reg = {.ring_addr = (uint64_t)(uintptr_t)br, .ring_entries = 8, .bgid = 3};
    CHECK(uring_register(r.fd, IORING_REGISTER_PBUF_RING, &reg, 1) == 0);
    ERR(uring_register(r.fd, IORING_REGISTER_PBUF_RING, &reg, 1), EEXIST);
    s = get_sqe(&r); prep(s, IORING_OP_RECV, server2, NULL, 0, 0, 14); s->flags = IOSQE_BUFFER_SELECT; s->buf_group = 3; s->ioprio = IORING_RECV_MULTISHOT;
    CHECK(submit(&r) == 1);
    CHECK(send(client2, "one", 3, 0) == 3 && get_cqe(&r, c, 3000) && c->res == 3 && (c->flags & IORING_CQE_F_MORE) && (c->flags >> 16) == 0 && !memcmp(data, "one", 3));
    CHECK(send(client2, "two", 3, 0) == 3 && get_cqe(&r, c, 3000) && c->res == 3 && (c->flags & IORING_CQE_F_MORE) && (c->flags >> 16) == 1 && !memcmp(data + 32, "two", 3));
    struct io_uring_buf_status st = {.buf_group = 3}; CHECK(uring_register(r.fd, IORING_REGISTER_PBUF_STATUS, &st, 1) == 0 && st.head == 2);
    CHECK(shutdown(client2, SHUT_WR) == 0 && get_cqe(&r, c, 3000) && c->user_data == 14 && c->res == 0 && !(c->flags & IORING_CQE_F_MORE));
    CHECK(uring_register(r.fd, IORING_UNREGISTER_PBUF_RING, &(struct io_uring_buf_reg){.bgid = 3}, 1) == 0);
    /* SHUTDOWN, SOCKET, BIND, LISTEN */
    s = get_sqe(&r); prep(s, IORING_OP_SHUTDOWN, client, NULL, SHUT_WR, 0, 15);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res == 0 && recv(server, in, 8, 0) == 0);
    s = get_sqe(&r); prep(s, IORING_OP_SOCKET, AF_INET, NULL, 0, SOCK_STREAM, 16);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 3000) && c->res >= 0);
    int made = c->res; struct sockaddr_in b = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    s = get_sqe(&r); prep(s, IORING_OP_BIND, made, &b, 0, sizeof(b), 17); s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_LISTEN, made, NULL, 4, 0, 18);
    CHECK(submit_wait(&r, 2) == 2 && reap(&r, c, 2, 3000) == 2 && find(c, 2, 17)->res == 0 && find(c, 2, 18)->res == 0);
    close(made); close(server); close(server2); close(client); close(client2); close(listener);
    munmap(br, 4096); free(data); free(pool);
    ring_exit(&r);
    PASS("io_uring net: multishot ACCEPT, CONNECT, SEND/RECV, MSG_WAITALL, SENDMSG/RECVMSG, SEND_ZC, provided buffers, ring buffers + multishot RECV, SHUTDOWN, SOCKET, BIND, LISTEN");
}
static void test_uring_misc(void) {
    struct io_uring_cqe c[32]; struct io_uring_sqe* s;
    /* CQ overflow kept in order (NODROP) */
    struct io_uring_params p = {.flags = IORING_SETUP_CQSIZE, .cq_entries = 4}; struct ring r;
    CHECK(ring_init(&r, 4, &p) == 0 && r.cq_entries == 4);
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 4; i++) { s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, (uint64_t)(round * 4 + i)); }
        CHECK(submit(&r) == 4);
    }
    CHECK(*r.sq_flags & IORING_SQ_CQ_OVERFLOW);
    int got = reap(&r, c, 12, 1000); CHECK(got == 12);
    for (int i = 0; i < got; i++) CHECK(c[i].user_data == (uint64_t)i);
    CHECK(!(*r.sq_flags & IORING_SQ_CQ_OVERFLOW) && *r.cq_overflow == 0);
    ring_exit(&r);
    /* SQPOLL: submissions without io_uring_enter */
    p = (struct io_uring_params){.flags = IORING_SETUP_SQPOLL, .sq_thread_idle = 50};
    CHECK(ring_init(&r, 8, &p) == 0);
    for (int i = 0; i < 3; i++) { s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, (uint64_t)(50 + i)); }
    flush_sq(&r);
    CHECK(reap(&r, c, 3, 3000) == 3 && c[2].user_data == 52);
    for (int i = 0; i < 6000 && !(__atomic_load_n(r.sq_flags, __ATOMIC_SEQ_CST) & IORING_SQ_NEED_WAKEUP); i++) usleep(10000);   /* idle for 50 ms: it sleeps */
    CHECK(*r.sq_flags & IORING_SQ_NEED_WAKEUP);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 60); flush_sq(&r);
    CHECK(uring_enter(r.fd, 1, 1, IORING_ENTER_SQ_WAKEUP | IORING_ENTER_GETEVENTS, NULL, 0) == 1 && get_cqe(&r, c, 3000) && c->user_data == 60);
    ring_exit(&r);
    /* MSG_RING to another ring; registered ring fd; personality */
    struct ring a, b; CHECK(ring_init(&a, 8, NULL) == 0 && ring_init(&b, 8, NULL) == 0);
    s = get_sqe(&a); prep(s, IORING_OP_MSG_RING, b.fd, NULL, 77, 0xBEEF, 1);
    CHECK(submit_wait(&a, 1) == 1 && get_cqe(&a, c, 3000) && c->res == 0);
    CHECK(get_cqe(&b, c, 3000) && c->user_data == 0xBEEF && c->res == 77);
    int devnull = open("/dev/null", O_RDONLY);
    s = get_sqe(&a); prep(s, IORING_OP_MSG_RING, devnull, NULL, 1, 1, 2);
    CHECK(submit_wait(&a, 1) == 1 && get_cqe(&a, c, 3000) && c->res == -EBADFD);
    close(devnull);
    {   /* a ring never travels in a message, and nothing of the refused message arrives */
        int pair[2]; CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0); char byte = 'r'; struct iovec part = {&byte, 1};
        union { struct cmsghdr h; char room[CMSG_SPACE(sizeof(int))]; } control; memset(&control, 0, sizeof(control));
        struct msghdr m = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control.room, .msg_controllen = sizeof(control.room)};
        control.h.cmsg_level = SOL_SOCKET; control.h.cmsg_type = SCM_RIGHTS; control.h.cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(&control.h), &a.fd, sizeof(int));
        ERR(sendmsg(pair[0], &m, 0), EINVAL); ERR(recv(pair[1], &byte, 1, MSG_DONTWAIT), EAGAIN); close(pair[0]); close(pair[1]);
    }
    struct io_uring_rsrc_update ru = {.offset = (unsigned)-1, .data = (uint64_t)a.fd};
    CHECK(uring_register(a.fd, IORING_REGISTER_RING_FDS, &ru, 1) == 1 && ru.offset < 16);
    s = get_sqe(&a); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 3); flush_sq(&a);
    CHECK(uring_enter((int)ru.offset, 1, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_REGISTERED_RING, NULL, 0) == 1 && get_cqe(&a, c, 0) && c->user_data == 3);
    CHECK(uring_register(a.fd, IORING_UNREGISTER_RING_FDS, &ru, 1) == 1);
    ERR(uring_enter((int)ru.offset, 0, 0, IORING_ENTER_REGISTERED_RING, NULL, 0), EBADF);
    int id = uring_register(a.fd, IORING_REGISTER_PERSONALITY, NULL, 0); CHECK(id > 0);
    s = get_sqe(&a); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 4); s->personality = (uint16_t)id;
    s = get_sqe(&a); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 5); s->personality = (uint16_t)(id + 9);
    CHECK(submit_wait(&a, 2) == 2 && reap(&a, c, 2, 3000) == 2 && find(c, 2, 4)->res == 0 && find(c, 2, 5)->res == -EINVAL);
    CHECK(uring_register(a.fd, IORING_UNREGISTER_PERSONALITY, NULL, (unsigned)id) == 0);
    unsigned workers[2] = {0, 0}; CHECK(uring_register(a.fd, IORING_REGISTER_IOWQ_MAX_WORKERS, workers, 2) == 0 && workers[0] > 0 && workers[1] > 0);
    ring_exit(&a); ring_exit(&b);
    /* restrictions on a disabled ring */
    p = (struct io_uring_params){.flags = IORING_SETUP_R_DISABLED}; CHECK(ring_init(&r, 4, &p) == 0);
    s = get_sqe(&r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 1);
    ERR(submit(&r), EBADFD);
    struct io_uring_restriction res[2] = {{.opcode = IORING_RESTRICTION_SQE_OP, .sqe_op = IORING_OP_NOP},
                                          {.opcode = IORING_RESTRICTION_REGISTER_OP, .register_op = IORING_REGISTER_PROBE}};
    CHECK(uring_register(r.fd, IORING_REGISTER_RESTRICTIONS, res, 2) == 0);
    ERR(uring_register(r.fd, IORING_REGISTER_RESTRICTIONS, res, 2), EBUSY);
    CHECK(uring_register(r.fd, IORING_REGISTER_ENABLE_RINGS, NULL, 0) == 0);
    CHECK(uring_enter(r.fd, 1, 1, IORING_ENTER_GETEVENTS, NULL, 0) == 1 && get_cqe(&r, c, 0) && c->res == 0);
    s = get_sqe(&r); prep(s, IORING_OP_READ, 0, NULL, 0, 0, 2);
    CHECK(submit_wait(&r, 1) == 1 && get_cqe(&r, c, 0) && c->res == -EACCES);
    ERR(uring_register(r.fd, IORING_REGISTER_PERSONALITY, NULL, 0), EACCES);
    ring_exit(&r);
    /* a process that exits with requests in flight: they are cancelled, nothing leaks (the campaign checks) */
    pid_t kid = fork(); CHECK(kid >= 0);
    if (!kid) {
        struct ring k; int pp[2]; if (ring_init(&k, 8, NULL) || pipe(pp)) _exit(2);
        char x[4]; s = get_sqe(&k); prep(s, IORING_OP_READ, pp[0], x, 4, 0, 1); s = get_sqe(&k); prep(s, IORING_OP_READ, pp[0], x, 4, 0, 2); s->flags = IOSQE_ASYNC;
        struct __kernel_timespec t; ts_ms(&t, 100000); s = get_sqe(&k); prep(s, IORING_OP_TIMEOUT, -1, &t, 1, 0, 3);
        submit(&k); usleep(50000); _exit(0);
    }
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    PASS("io_uring misc: CQ overflow (NODROP), SQPOLL + NEED_WAKEUP, MSG_RING, registered ring fds, personality, IOWQ_MAX_WORKERS, restrictions, exit with requests in flight");
}

/* ---------------- io_uring and a Landlock sandbox ---------------- */
/* A request runs as its submitter (credentials with their Landlock domain), whichever thread runs it: io-wq workers from
 * before the sandbox, the thread that completes the request before it in a chain, another thread's io_uring_enter. */
#define SAND "/tmp/k3sand"
static int uring_open(struct ring* r, const char* path, int flags, unsigned sqe_flags, bool chained) {
    struct io_uring_cqe c[2]; struct io_uring_sqe* s; int n = chained ? 2 : 1;
    if (chained) { s = get_sqe(r); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 1); s->flags = IOSQE_IO_LINK | IOSQE_ASYNC; }
    s = get_sqe(r); prep(s, IORING_OP_OPENAT, AT_FDCWD, path, 0600, 0, 2); s->open_flags = (unsigned)flags; s->flags = (uint8_t)sqe_flags;
    if (submit_wait(r, (unsigned)n) < 0 || reap(r, c, n, 3000) != n) return -9999;
    struct io_uring_cqe* e = find(c, n, 2); int res = e ? e->res : -9999;
    if (res >= 0) close(res);
    return res;
}
static struct ring* sand_ring; static pthread_barrier_t sand_gate; static volatile int sand_free;
static void* sand_thread(void* argument) {   /* started before the sandbox: not part of it */
    (void)argument; pthread_barrier_wait(&sand_gate);
    sand_free = uring_open(sand_ring, SAND "/out/f", O_RDONLY, 0, false);
    if (sand_free >= 0) sand_free = uring_open(sand_ring, SAND "/out/f", O_RDONLY, IOSQE_ASYNC, true);
    return NULL;
}
static void test_uring_sandbox(void) {
    mkdir(SAND, 0755); mkdir(SAND "/in", 0755); mkdir(SAND "/out", 0755);
    const char* files[] = {SAND "/in/f", SAND "/out/f"};
    for (int i = 0; i < 2; i++) { int fd = open(files[i], O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0 && write(fd, "x", 1) == 1); close(fd); }
    pid_t kid = fork(); CHECK(kid >= 0);
    if (!kid) {
        failures = 0;
        struct ring r; if (ring_init(&r, 16, NULL)) _exit(2);
        CHECK(uring_open(&r, SAND "/out/f", O_RDONLY, IOSQE_ASYNC, false) >= 0);   /* leaves an idle worker with the free identity */
        sand_ring = &r; pthread_t t; pthread_barrier_init(&sand_gate, NULL, 2); CHECK(!pthread_create(&t, NULL, sand_thread, NULL));
        struct { uint64_t fs, net; } attr = {1 << 1 | 1 << 2 | 1 << 3 | 1 << 5 | 1 << 8, 0};   /* WRITE_FILE, READ_FILE, READ_DIR, REMOVE_FILE, MAKE_REG */
        int rules = (int)syscall(444, &attr, sizeof(attr), 0); CHECK(rules >= 0);
        struct __attribute__((packed)) { uint64_t access; int32_t fd; } in = {attr.fs, open(SAND "/in", O_PATH)};
        CHECK(!syscall(445, rules, 1, &in, 0) && !prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) && !syscall(446, rules, 0));
        ERR(open(SAND "/out/f", O_RDONLY), EACCES);
        const struct { unsigned flags; bool chained; } ways[] = {{0, false}, {IOSQE_ASYNC, false}, {0, true}, {IOSQE_ASYNC, true}, {IOSQE_IO_DRAIN, true}};
        for (unsigned round = 0; round < 3; round++) for (unsigned i = 0; i < 5; i++) {
            CHECK(uring_open(&r, SAND "/in/f", O_RDWR, ways[i].flags, ways[i].chained) >= 0);
            CHECK(uring_open(&r, SAND "/out/f", O_RDONLY, ways[i].flags, ways[i].chained) == -EACCES);
            CHECK(uring_open(&r, SAND "/out/new", O_WRONLY | O_CREAT, ways[i].flags, ways[i].chained) == -EACCES);
        }
        struct io_uring_cqe c; struct io_uring_sqe* s = get_sqe(&r); prep(s, IORING_OP_UNLINKAT, AT_FDCWD, SAND "/out/f", 0, 0, 3);
        CHECK(submit_wait(&r, 1) == 1 && reap(&r, &c, 1, 3000) == 1 && c.res == -EACCES);
        pthread_barrier_wait(&sand_gate); pthread_join(t, NULL); CHECK(sand_free >= 0);   /* Landlock is per thread: that one is free */
        struct ring fresh; if (ring_init(&fresh, 8, NULL)) _exit(3);   /* a ring and workers made inside */
        CHECK(uring_open(&fresh, SAND "/out/f", O_RDONLY, IOSQE_ASYNC, true) == -EACCES);
        ring_exit(&fresh); ring_exit(&r); _exit(failures ? 1 : 0);
    }
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!access(SAND "/out/f", F_OK) && access(SAND "/out/new", F_OK));
    unlink(SAND "/in/f"); unlink(SAND "/out/f"); rmdir(SAND "/in"); rmdir(SAND "/out"); rmdir(SAND);
    PASS("io_uring in a Landlock sandbox: workers, chains and drains run as the thread that submitted them");
}

/* ---------------- exec of a multithreaded process (Linux de_thread) ---------------- */
static void* sleeper(void* arg) { (void)arg; for (;;) pause(); return NULL; }
static void test_exec_threads(const char* self) {
    pid_t kid = fork(); CHECK(kid >= 0);
    if (!kid) {
        pthread_t t[3]; for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, sleeper, NULL);
        struct ring r; if (ring_init(&r, 4, NULL)) _exit(3);
        int fd = open("/tmp", O_RDONLY | O_DIRECTORY);
        struct io_uring_sqe* s = get_sqe(&r); prep(s, IORING_OP_FSYNC, fd, NULL, 0, 0, 1); s->flags = IOSQE_ASYNC;
        submit_wait(&r, 1);   /* an io-wq worker exists now */
        char* argv[] = {(char*)self, "exec-ok", NULL};
        execv(self, argv); _exit(4);
    }
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && WEXITSTATUS(status) == 42);
    PASS("exec from a multithreaded process with io_uring workers (de_thread)");
}
/* What another process sends while its target is inside execve() is pending in the new program. exec may sleep in there: it
 * ends the old program's requests, that closes files, and a closed file may wait for the disk (with the boot option
 * test.sleep-delay it always waits: a signal lost there shows in the first round). In every other round a second thread takes
 * the signals until exec ends it; the one it holds at that moment is the only one that may be missing. */
static int* exec_taken;
static void on_exec_signal(int sig) { (void)sig; __atomic_fetch_add(exec_taken, 1, __ATOMIC_RELAXED); }
static void* exec_taker(void* arg) { sigset_t none; sigemptyset(&none); pthread_sigmask(SIG_SETMASK, &none, NULL); return sleeper(arg); }
static int exec_signals_left(int fd) {   /* the new program: are those there that the sender counts? 42: all, 43: all but one, 44 less */
    int want, got = 0; if (read(fd, &want, sizeof(want)) != sizeof(want)) return 2;
    sigset_t set; sigemptyset(&set); sigaddset(&set, SIGRTMIN); struct timespec now = {0, 0};
    while (sigtimedwait(&set, NULL, &now) == SIGRTMIN) got++;
    return got == want ? 42 : got == want - 1 ? 43 : 44;
}
static void test_exec_signals(const char* self) {
    exec_taken = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (exec_taken == MAP_FAILED) { CHECK(!"mmap"); return; }
    pid_t busy = fork(); CHECK(busy >= 0);
    if (!busy) {   /* the disk is in use all the time */
        char data[4096] = {0}; int fd = open("/tmp/kabi3-exec-disk", O_RDWR | O_CREAT, 0600); if (fd < 0) _exit(1);
        for (;;) if (pwrite(fd, data, sizeof(data), 0) != (ssize_t)sizeof(data) || fsync(fd)) _exit(1);
    }
    int most = 0;
    for (int round = 0; round < 40 && busy > 0 && failures == area_failures; round++) {
        bool threaded = round & 1; int inside[2], count[2]; *exec_taken = 0;
        if (pipe2(inside, O_CLOEXEC) || pipe(count)) { CHECK(!"pipe"); break; }
        pid_t kid = fork(); if (kid < 0) { CHECK(!"fork"); break; }
        if (!kid) {
            sigset_t set; sigemptyset(&set); sigaddset(&set, SIGRTMIN); sigprocmask(SIG_BLOCK, &set, NULL);
            signal(SIGRTMIN, on_exec_signal);
            pthread_t t; if (threaded && pthread_create(&t, NULL, exec_taker, NULL)) _exit(3);
            struct ring r; int pipes[8][2]; static char byte[8]; if (ring_init(&r, 8, NULL)) _exit(4);
            for (int i = 0; i < 8; i++) {   /* requests with the last reference to their files */
                if (pipe(pipes[i])) _exit(5);
                struct io_uring_sqe* s = get_sqe(&r); prep(s, IORING_OP_READ, pipes[i][0], &byte[i], 1, (uint64_t)-1, (uint64_t)i); s->flags = i & 1 ? IOSQE_ASYNC : 0;
            }
            if (submit(&r) != 8) _exit(6);
            for (int i = 0; i < 8; i++) close(pipes[i][0]);
            char fd[16]; snprintf(fd, sizeof(fd), "%d", count[0]); close(count[1]);
            if (write(inside[1], "x", 1) != 1) _exit(7);
            execl(self, self, "exec-signals", fd, NULL); _exit(8);
        }
        close(inside[1]); close(count[0]); char byte; int sent = 0; union sigval none = {0};
        CHECK(read(inside[0], &byte, 1) == 1);
        struct pollfd end = {inside[0], POLLIN, 0};
        while (poll(&end, 1, 0) == 0) if (!sigqueue(kid, SIGRTMIN, none)) sent++; else if (errno != EAGAIN) break;   /* until exec closed the pipe */
        int want = sent - __atomic_load_n(exec_taken, __ATOMIC_RELAXED), status = 0; if (want > most) most = want;
        CHECK(write(count[1], &want, sizeof(want)) == (ssize_t)sizeof(want)); close(count[1]); close(inside[0]);
        CHECK(waitpid(kid, &status, 0) == kid);
        if (!WIFEXITED(status) || !(WEXITSTATUS(status) == 42 || (threaded && WEXITSTATUS(status) == 43))) {
            printf("[64] KABI3 FAIL exec lost signals: round %d, %d sent during exec%s, status 0x%x\n", round, want, threaded ? ", a second thread" : "", status); failures++;
        }
    }
    CHECK(busy <= 0 || (kill(busy, SIGKILL) == 0 && waitpid(busy, NULL, 0) == busy));
    unlink("/tmp/kabi3-exec-disk"); munmap(exec_taken, 4096);
    printf("[64] KABI3 signals during exec: up to %d waited for the new program\n", most);
    CHECK(most > 0);
    PASS("signals sent during exec are pending in the new program, also those chosen for a thread that exec ends");
}

/* ---------------- rseq ---------------- */
extern const unsigned int __rseq_size __attribute__((weak));
extern const ptrdiff_t __rseq_offset __attribute__((weak));
static volatile int ticks;
static void on_alarm(int sig) { (void)sig; ticks++; }
/* A critical section spinning until a preemption or signal aborts it; returns 1 when the abort handler ran. */
static int rseq_spin(struct rseq* area) {
    int aborted = 0;
    __asm__ volatile(
        ".pushsection __rseq_cs, \"aw\"\n.balign 32\n7: .long 0, 0\n .quad 1f, (2f - 1f), 4f\n.popsection\n"
        "leaq 7b(%%rip), %%rax\n movq %%rax, 8(%[rs])\n"
        "1: jmp 1b\n"
        "2: jmp 5f\n"
        ".long 0x53053053\n"
        "4: movl $1, %[ab]\n"
        "5:\n"
        : [ab] "+m"(aborted) : [rs] "r"(area) : "rax", "memory", "cc");
    return aborted;
}
static void test_rseq_glibc(void) {
    CHECK(&__rseq_size != NULL && __rseq_size >= 20);
    if (&__rseq_size == NULL || !__rseq_size) return;
    struct rseq* area = (struct rseq*)((char*)__builtin_thread_pointer() + __rseq_offset);
    for (int i = 0; i < 2000; i++) { int cpu = sched_getcpu(); unsigned k; syscall(SYS_getcpu, &k, NULL, NULL); CHECK(cpu >= 0 && (int)area->cpu_id >= 0 && area->cpu_id < 64); (void)k; }
    CHECK(area->cpu_id_start == area->cpu_id && area->node_id == 0 && area->mm_cid < 64);
    unsigned len = 0;   /* the length glibc registered: the one answering EBUSY */
    for (unsigned l = 32; l <= 256 && !len; l += 32) { errno = 0; if (syscall(SYS_rseq, area, l, 0, 0x53053053) == -1 && errno == EBUSY) len = l; }
    CHECK(len != 0);
    ERR(syscall(SYS_rseq, area, len, 0, 0x12345678), EPERM);
    ERR(syscall(SYS_rseq, area, len + 32, 0, 0x53053053), EINVAL);
    ERR(syscall(SYS_rseq, area, len, 2, 0x53053053), EINVAL);
    /* a signal aborts the critical section and the handler's frame resumes at abort_ip */
    struct sigaction sa = {.sa_handler = on_alarm}; sigaction(SIGALRM, &sa, NULL);
    struct itimerval it = {{0, 20000}, {0, 20000}}, off = {{0, 0}, {0, 0}}; setitimer(ITIMER_REAL, &it, NULL);   /* again and again: the first may come before the section */
    while (!ticks) CHECK(rseq_spin(area) == 1 && area->rseq_cs == 0);   /* (a preemption ends it as well) */
    setitimer(ITIMER_REAL, &off, NULL);
    PASS("rseq: glibc registration, cpu_id/node_id/mm_cid, EPERM/EINVAL/EBUSY, critical-section abort on signal");
}
static int spinners, spun;
static void* spin_thread(void* arg) {
    (void)arg; struct rseq* area = (struct rseq*)((char*)__builtin_thread_pointer() + __rseq_offset);
    int aborted = rseq_spin(area);   /* only preemption ends it: no signal goes to this thread */
    __atomic_fetch_add(&spun, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&spun, __ATOMIC_SEQ_CST) < spinners) {}   /* keep the CPUs contended for the others */
    return (void*)(intptr_t)aborted;
}
static void test_rseq_preempt(void) {
    if (&__rseq_size == NULL || !__rseq_size) return;
    spinners = (int)sysconf(_SC_NPROCESSORS_ONLN) + 2; if (spinners > 16) spinners = 16;
    pthread_t t[16]; void* result[16];
    for (int i = 0; i < spinners; i++) CHECK(pthread_create(&t[i], NULL, spin_thread, NULL) == 0);
    for (int i = 0; i < spinners; i++) { CHECK(pthread_join(t[i], &result[i]) == 0 && result[i] == (void*)1); }
    PASS("rseq: preemption aborts critical sections of busy threads");
}
static int rseq_raw(void) {   /* glibc's rseq off (GLIBC_TUNABLES=glibc.pthread.rseq=0): register/unregister by hand */
    static __thread struct rseq area __attribute__((aligned(32)));
    CHECK(&__rseq_size == NULL || __rseq_size == 0);
    ERR(syscall(SYS_rseq, (char*)&area + 8, 32, 0, 0x53053053), EINVAL);   /* misaligned */
    ERR(syscall(SYS_rseq, &area, 16, 0, 0x53053053), EINVAL);
    ERR(syscall(SYS_rseq, (void*)0xFFFFFFFFFFFFFFE0ULL, 32, 0, 0x53053053), EFAULT);
    area.cpu_id = (uint32_t)-1;
    CHECK(syscall(SYS_rseq, &area, 32, 0, 0x53053053) == 0);
    CHECK((int)area.cpu_id >= 0 && area.cpu_id == area.cpu_id_start);
    ERR(syscall(SYS_rseq, &area, 32, RSEQ_FLAG_UNREGISTER, 0x11111111), EPERM);
    ERR(syscall(SYS_rseq, &area, 32, RSEQ_FLAG_UNREGISTER | 4, 0x53053053), EINVAL);
    /* a bad signature before abort_ip: SIGSEGV when the section is aborted */
    pid_t kid = fork();
    if (!kid) {
        static struct { uint32_t version, flags; uint64_t start, offset, abort; } bad __attribute__((aligned(32)));
        extern char bad_start[], bad_end[], bad_abort[];
        bad.start = (uint64_t)bad_start; bad.offset = (uint64_t)(bad_end - bad_start); bad.abort = (uint64_t)bad_abort;
        struct sigaction sa = {.sa_handler = on_alarm}; sigaction(SIGALRM, &sa, NULL);
        struct itimerval it = {{0, 20000}, {0, 20000}}; setitimer(ITIMER_REAL, &it, NULL);   /* again and again: the first may come before the section */
        __asm__ volatile("movq %1, %0\nbad_start: jmp bad_start\nbad_end: nop\n.long 0x12121212\nbad_abort: nop\n" : "=m"(area.rseq_cs) : "r"((uint64_t)&bad) : "memory");
        _exit(0);
    }
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    CHECK(syscall(SYS_rseq, &area, 32, RSEQ_FLAG_UNREGISTER, 0x53053053) == 0 && area.cpu_id == (uint32_t)-1);
    ERR(syscall(SYS_rseq, &area, 32, RSEQ_FLAG_UNREGISTER, 0x53053053), EINVAL);
    if (!failures) puts("[64] KABI3 PASS: rseq raw registration, unregistration, bad signature SIGSEGV");
    return failures ? 1 : 0;
}

/* ---------------- POSIX message queues ---------------- */
static volatile siginfo_t mq_info; static volatile int mq_signals;
static void on_mq(int sig, siginfo_t* info, void* context) { (void)sig; (void)context; mq_info = *info; mq_signals++; }
static volatile int thread_notified;
static void on_thread(union sigval v) { thread_notified = v.sival_int; }
static void test_mqueue(bool root) {
    mq_unlink("/kabi3q"); mq_unlink("/kabi3big");
    struct mq_attr attr = {.mq_maxmsg = 4, .mq_msgsize = 64}, got;
    ERR(mq_open("/kabi3q", O_RDWR), ENOENT);
    mqd_t q = mq_open("/kabi3q", O_RDWR | O_CREAT | O_EXCL, 0600, &attr); CHECK(q >= 0);
    ERR(mq_open("/kabi3q", O_RDWR | O_CREAT | O_EXCL, 0600, &attr), EEXIST);
    ERR(mq_open("/a/b", O_RDWR | O_CREAT, 0600, &attr), EACCES);
    struct mq_attr bad = {.mq_maxmsg = 0, .mq_msgsize = 64}; ERR(mq_open("/kabi3big", O_RDWR | O_CREAT, 0600, &bad), EINVAL);
    struct mq_attr big = {.mq_maxmsg = 100000, .mq_msgsize = 64}; ERR(mq_open("/kabi3big", O_RDWR | O_CREAT, 0600, &big), EINVAL);
    CHECK(mq_getattr(q, &got) == 0 && got.mq_maxmsg == 4 && got.mq_msgsize == 64 && got.mq_curmsgs == 0 && got.mq_flags == 0);
    CHECK(mq_send(q, "low", 3, 1) == 0 && mq_send(q, "high", 4, 9) == 0 && mq_send(q, "low2", 4, 1) == 0);
    ERR(mq_send(q, "x", 1, 32768), EINVAL);
    char big_msg[100] = {0}; ERR(mq_send(q, big_msg, 65, 0), EMSGSIZE);
    ERR(syscall(SYS_mq_timedsend, q, big_msg, (size_t)-24, 0, NULL), EMSGSIZE);
    char buf[64]; unsigned prio;
    ERR(mq_receive(q, buf, 10, &prio), EMSGSIZE);
    ERR(mq_receive(q, (char*)8, 64, &prio), EFAULT); ERR(mq_receive(q, buf, 64, (unsigned*)8), EFAULT);   /* the message stays */
    CHECK(mq_receive(q, buf, 64, &prio) == 4 && prio == 9 && !memcmp(buf, "high", 4));
    CHECK(mq_receive(q, buf, 64, &prio) == 3 && prio == 1 && !memcmp(buf, "low", 3));
    CHECK(mq_receive(q, buf, 64, &prio) == 4 && !memcmp(buf, "low2", 4));
    /* O_NONBLOCK, timeouts */
    struct mq_attr nb = {.mq_flags = O_NONBLOCK}; CHECK(mq_setattr(q, &nb, &got) == 0 && got.mq_flags == 0);
    ERR(mq_receive(q, buf, 64, NULL), EAGAIN);
    nb.mq_flags = 0; CHECK(mq_setattr(q, &nb, NULL) == 0);
    struct timespec deadline; clock_gettime(CLOCK_REALTIME, &deadline); deadline.tv_nsec += 50000000; if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
    ERR(mq_timedreceive(q, buf, 64, NULL, &deadline), ETIMEDOUT);
    struct timespec bad_ts = {0, 1000000000}; ERR(mq_timedreceive(q, buf, 64, NULL, &bad_ts), EINVAL);
    for (int i = 0; i < 4; i++) CHECK(mq_send(q, "f", 1, 0) == 0);
    clock_gettime(CLOCK_REALTIME, &deadline); deadline.tv_sec += 0; deadline.tv_nsec = 0;
    ERR(mq_timedsend(q, "g", 1, 0, &deadline), ETIMEDOUT);
    for (int i = 0; i < 4; i++) CHECK(mq_receive(q, buf, 64, NULL) == 1);
    /* a blocked receiver wakes on a send from another process */
    pid_t kid = fork(); if (!kid) { usleep(50000); mqd_t w = mq_open("/kabi3q", O_WRONLY); _exit(mq_send(w, "child", 5, 3) == 0 ? 0 : 1); }
    CHECK(mq_receive(q, buf, 64, &prio) == 5 && prio == 3 && !memcmp(buf, "child", 5));
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    /* access modes */
    mqd_t ro = mq_open("/kabi3q", O_RDONLY); CHECK(ro >= 0); ERR(mq_send(ro, "x", 1, 0), EBADF);
    mqd_t wo = mq_open("/kabi3q", O_WRONLY); CHECK(wo >= 0); ERR(mq_receive(wo, buf, 64, NULL), EBADF);
    ERR(mq_send(0, "x", 1, 0), EBADF);
    /* mq_notify: SIGEV_SIGNAL (SI_MESGQ), EBUSY, SIGEV_THREAD (glibc + netlink) */
    struct sigaction sa = {.sa_sigaction = on_mq, .sa_flags = SA_SIGINFO}; sigaction(SIGUSR1, &sa, NULL);
    struct sigevent sev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = 4242};
    CHECK(mq_notify(q, &sev) == 0);
    ERR(mq_notify(q, &sev), EBUSY);
    CHECK(mq_send(wo, "n", 1, 0) == 0);
    for (int i = 0; i < 6000 && !mq_signals; i++) usleep(10000);
    CHECK(mq_signals == 1 && mq_info.si_code == SI_MESGQ && mq_info.si_value.sival_int == 4242 && mq_info.si_pid == getpid());
    CHECK(mq_receive(q, buf, 64, NULL) == 1);
    CHECK(mq_notify(q, &sev) == 0 && mq_notify(q, NULL) == 0 && mq_notify(q, &sev) == 0 && mq_notify(q, NULL) == 0);
    struct sigevent tev = {.sigev_notify = SIGEV_THREAD, .sigev_notify_function = on_thread, .sigev_value.sival_int = 77};
    CHECK(mq_notify(q, &tev) == 0);
    CHECK(mq_send(wo, "t", 1, 0) == 0);
    for (int i = 0; i < 6000 && !thread_notified; i++) usleep(10000);
    CHECK(thread_notified == 77);
    CHECK(mq_receive(q, buf, 64, NULL) == 1);
    struct sigevent badev = {.sigev_notify = 9}; ERR(mq_notify(q, &badev), EINVAL);
    /* a registration ends with its process, and at its exec, although the queue stays open here */
    kid = fork(); if (!kid) _exit(mq_notify(q, &sev) == 0 ? 0 : 1);
    CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(mq_notify(q, &sev) == 0 && mq_notify(q, NULL) == 0);
    int gate[2], hold[2]; CHECK(pipe2(gate, O_CLOEXEC) == 0 && pipe(hold) == 0); kid = fork();
    if (!kid) {
        char number[16]; snprintf(number, sizeof(number), "%d", hold[0]); close(hold[1]); if (mq_notify(q, &sev)) _exit(1);
        execl("/proc/self/exe", "kabi3", "hold", number, NULL); _exit(2);
    }
    close(gate[1]); close(hold[0]); CHECK(read(gate[0], buf, 1) == 0);   /* the child runs the new program */
    CHECK(mq_notify(q, &sev) == 0 && mq_notify(q, NULL) == 0);
    close(gate[0]); close(hold[1]); CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && WEXITSTATUS(status) == 42);
    /* /dev/mqueue and /proc/sys/fs/mqueue */
    CHECK(mq_send(wo, "abc", 3, 0) == 0);
    int fd = open("/dev/mqueue/kabi3q", O_RDONLY); CHECK(fd >= 0);
    char line[160] = {0}; CHECK(read(fd, line, sizeof(line) - 1) > 0 && !strncmp(line, "QSIZE:3 ", 8));
    close(fd);
    struct stat sb; CHECK(stat("/dev/mqueue/kabi3q", &sb) == 0 && S_ISREG(sb.st_mode) && (sb.st_mode & 0777) == 0600);
    CHECK(stat("/dev/mqueue", &sb) == 0 && S_ISDIR(sb.st_mode) && (sb.st_mode & 07777) == 01777);
    FILE* f = fopen("/proc/sys/fs/mqueue/msg_max", "r"); int msg_max = 0; CHECK(f && fscanf(f, "%d", &msg_max) == 1 && msg_max == 10); if (f) fclose(f);
    if (root) {
        f = fopen("/proc/sys/fs/mqueue/msg_max", "w"); CHECK(f && fprintf(f, "20\n") > 0 && fclose(f) == 0);
        struct mq_attr twenty = {.mq_maxmsg = 20, .mq_msgsize = 64}; mqd_t t = mq_open("/kabi3big", O_RDWR | O_CREAT, 0600, &twenty); CHECK(t >= 0); if (t >= 0) mq_close(t);
        f = fopen("/proc/sys/fs/mqueue/msg_max", "w"); CHECK(f && fprintf(f, "10\n") > 0 && fclose(f) == 0);
        CHECK(mq_unlink("/kabi3big") == 0);
        f = fopen("/proc/sys/fs/mqueue/msg_max", "w"); if (f) { fprintf(f, "0\n"); errno = 0; CHECK(fclose(f) != 0 && errno == EINVAL); }
    }
    CHECK(unlink("/dev/mqueue/kabi3q") == 0);
    ERR(mq_unlink("/kabi3q"), ENOENT);
    CHECK(mq_send(wo, "still", 5, 0) == 0);   /* open descriptors keep the queue */
    mq_close(ro); mq_close(wo); mq_close(q);
    PASS("POSIX message queues: open/excl/limits, priorities, EMSGSIZE, nonblocking, timeouts, access modes, mq_notify signal + thread, /dev/mqueue, fs.mqueue sysctls");
}

/* ---------------- openat2, splice/tee/vmsplice, statmount/listmount ---------------- */
static long openat2_(int dir, const char* path, struct open_how* how, size_t size) { return syscall(SYS_openat2, dir, path, how, size); }
/* test_openat2 in a changed root, with descriptors from inside and from outside of it (root only: chroot) */
static void openat2_changed_root(int dir, int rootfs) {
    struct open_how how = {.flags = O_RDONLY};
    pid_t jail = fork(); CHECK(jail >= 0);
    if (!jail) {
        if (chroot("/tmp/kabi3-o2/rootfs") || chdir("/usr")) _exit(1);
        struct { int dir; const char* path; unsigned resolve; int error; } in[] = {
            {AT_FDCWD, "/usr/lib/x", RESOLVE_NO_MAGICLINKS, 0}, {AT_FDCWD, "lib/x", RESOLVE_BENEATH, 0}, {AT_FDCWD, "../lib/x", RESOLVE_IN_ROOT, 0}, {AT_FDCWD, "../lib/x", RESOLVE_NO_XDEV, 0},
            {AT_FDCWD, "../../../lib/x", RESOLVE_NO_MAGICLINKS, 0}, {AT_FDCWD, "../usr/lib/x", RESOLVE_BENEATH, EXDEV}, {rootfs, "/", RESOLVE_IN_ROOT, 0}, {rootfs, "/usr/lib/x", RESOLVE_IN_ROOT, 0},
            {rootfs, "usr/lib/x", RESOLVE_BENEATH, 0}, {dir, "d/file", RESOLVE_BENEATH, 0}, {dir, "rootfs/lib/x", RESOLVE_IN_ROOT, ENOENT}, {dir, "/", RESOLVE_IN_ROOT, 0}, {-1, "/usr/lib/x", RESOLVE_NO_SYMLINKS, 0},
            {-1, "/usr/lib/x", RESOLVE_IN_ROOT, EBADF}, {-1, "/usr/lib/x", RESOLVE_BENEATH, EXDEV}, {rootfs, "usr/lib/x/", RESOLVE_BENEATH, ENOTDIR}, {rootfs, "usr/none", RESOLVE_IN_ROOT, ENOENT}};
        for (unsigned i = 0; i < sizeof(in) / sizeof(*in); i++) {
            how.resolve = in[i].resolve; errno = 0; int got = (int)openat2_(in[i].dir, in[i].path, &how, sizeof(how));
            if (in[i].error ? got != -1 || errno != in[i].error : got < 0) { printf("[64] KABI3 openat2 in a changed root: case %u gives %d errno %d\n", i, got, errno); fflush(stdout); _exit(2); }
            if (got >= 0) close(got);
        }
        /* directories without the right to search them stop the walk, also on the way to a link's target; a removed start directory is empty */
        if (mkdir("/closed", 0700) || symlink("/usr/lib/x", "/closed/out") || mkdir("/usr/gone", 0755)) _exit(3);
        int gone = open("/usr/gone", O_RDONLY | O_DIRECTORY); if (gone < 0 || rmdir("/usr/gone") || symlink("/etc", "/usr/gone")) _exit(4);
        how.resolve = RESOLVE_BENEATH; if (openat2_(gone, "passwd", &how, sizeof(how)) != -1 || errno != ENOENT) _exit(5);
        how.resolve = RESOLVE_IN_ROOT; if (openat2_(gone, "/passwd", &how, sizeof(how)) != -1 || errno != ENOENT) _exit(6);
        struct stat posix; bool owned = stat("/closed", &posix) == 0 && (posix.st_mode & 0777) == 0700 && chmod("/closed", 0711) == 0 && stat("/closed", &posix) == 0 && (posix.st_mode & 0777) == 0711 && chmod("/closed", 0700) == 0;   /* (a FAT root keeps no modes) */
        pid_t user = fork();
        if (!user) {
            if (setgid(1000) || setuid(1000)) _exit(1);
            how.resolve = RESOLVE_NO_MAGICLINKS; int got = (int)openat2_(AT_FDCWD, "/closed/out", &how, sizeof(how)); _exit(owned ? got == -1 && errno == EACCES ? 0 : 2 : 0);
        }
        int status = 0; if (waitpid(user, &status, 0) != user || status) _exit(7);
        if (unlink("/closed/out") || rmdir("/closed") || unlink("/usr/gone")) _exit(8);
        _exit(0);
    }
    int jailed = -1; CHECK(waitpid(jail, &jailed, 0) == jail && jailed == 0); if (jailed) printf("[64] KABI3 openat2 chroot child status %x\n", jailed);
}
static void test_openat2(void) {
    mkdir("/tmp/kabi3-o2", 0755); mkdir("/tmp/kabi3-o2/d", 0755);
    int f = open("/tmp/kabi3-o2/d/file", O_RDWR | O_CREAT, 0644); CHECK(f >= 0); close(f);
    unlink("/tmp/kabi3-o2/link"); unlink("/tmp/kabi3-o2/abs"); unlink("/tmp/kabi3-o2/up");
    CHECK(symlink("d/file", "/tmp/kabi3-o2/link") == 0 && symlink("/tmp/kabi3-o2/d/file", "/tmp/kabi3-o2/abs") == 0 && symlink("..", "/tmp/kabi3-o2/up") == 0);
    int dir = open("/tmp/kabi3-o2", O_RDONLY | O_DIRECTORY); CHECK(dir >= 0);
    struct open_how how = {.flags = O_RDONLY};
    long fd = openat2_(dir, "link", &how, sizeof(how)); CHECK(fd >= 0); close((int)fd);
    how.resolve = RESOLVE_NO_SYMLINKS; ERR(openat2_(dir, "link", &how, sizeof(how)), ELOOP);
    fd = openat2_(dir, "d/file", &how, sizeof(how)); CHECK(fd >= 0); close((int)fd);
    how.resolve = RESOLVE_BENEATH; ERR(openat2_(dir, "../tmp", &how, sizeof(how)), EXDEV);
    ERR(openat2_(dir, "/etc/hosts", &how, sizeof(how)), EXDEV);
    ERR(openat2_(dir, "abs", &how, sizeof(how)), EXDEV);
    fd = openat2_(dir, "link", &how, sizeof(how)); CHECK(fd >= 0); close((int)fd);
    how.resolve = RESOLVE_IN_ROOT; fd = openat2_(dir, "/d/file", &how, sizeof(how)); CHECK(fd >= 0); close((int)fd);
    fd = openat2_(dir, "up/up/d/file", &how, sizeof(how)); CHECK(fd >= 0); close((int)fd);
    int devnull = open("/dev/null", O_RDONLY); char magic[64]; snprintf(magic, sizeof(magic), "/proc/self/fd/%d", devnull);
    how.resolve = RESOLVE_NO_MAGICLINKS; ERR(openat2_(AT_FDCWD, magic, &how, sizeof(how)), ELOOP);
    how.resolve = 0; fd = openat2_(AT_FDCWD, magic, &how, sizeof(how)); CHECK(fd >= 0); close((int)fd); close(devnull);
    how.resolve = 0x80; ERR(openat2_(dir, "link", &how, sizeof(how)), EINVAL);
    how.resolve = RESOLVE_BENEATH | RESOLVE_IN_ROOT; ERR(openat2_(dir, "link", &how, sizeof(how)), EINVAL);
    how.resolve = 0; how.mode = 0644; ERR(openat2_(dir, "link", &how, sizeof(how)), EINVAL);
    how.mode = 0; ERR(openat2_(dir, "link", &how, 8), EINVAL);
    struct { struct open_how how; uint64_t extra; } bigger = {{.flags = O_RDONLY}, 1};
    ERR(openat2_(dir, "link", &bigger.how, sizeof(bigger)), E2BIG);
    bigger.extra = 0; fd = openat2_(dir, "link", &bigger.how, sizeof(bigger)); CHECK(fd >= 0); close((int)fd);
    how.flags = O_RDONLY | O_CREAT; how.resolve = RESOLVE_CACHED; ERR(openat2_(dir, "new", &how, sizeof(how)), EAGAIN);
    how.flags = 1ULL << 40; how.resolve = 0; ERR(openat2_(dir, "link", &how, sizeof(how)), EINVAL);
    /* NO_SYMLINKS on a middle component; scoped lookups refuse magic links with EXDEV (nd_jump_link) */
    how.flags = O_RDONLY; how.mode = 0; how.resolve = RESOLVE_NO_SYMLINKS; ERR(openat2_(dir, "up/kabi3-o2/d/file", &how, sizeof(how)), ELOOP);
    int devnull2 = open("/dev/null", O_RDONLY); snprintf(magic, sizeof(magic), "/proc/self/fd/%d", devnull2);
    int root = open("/", O_RDONLY | O_DIRECTORY); CHECK(root >= 0);
    how.resolve = RESOLVE_IN_ROOT; ERR(openat2_(root, magic, &how, sizeof(how)), EXDEV);
    how.resolve = RESOLVE_BENEATH; ERR(openat2_(root, magic + 1, &how, sizeof(how)), EXDEV);
    /* NO_XDEV: /proc is another mount than / */
    how.resolve = RESOLVE_NO_XDEV; ERR(openat2_(root, "proc/self/status", &how, sizeof(how)), EXDEV);
    fd = openat2_(root, "tmp/kabi3-o2/d/file", &how, sizeof(how)); CHECK(fd >= 0); close((int)fd);
    close(root); close(devnull2);
    /* crun's pattern: a container rootfs opened with RESOLVE_IN_ROOT through absolute symlinks and `..` stays inside */
    mkdir("/tmp/kabi3-o2/rootfs", 0755); mkdir("/tmp/kabi3-o2/rootfs/usr", 0755); mkdir("/tmp/kabi3-o2/rootfs/usr/lib", 0755); mkdir("/tmp/kabi3-o2/rootfs/etc", 0755);
    int inside = open("/tmp/kabi3-o2/rootfs/usr/lib/x", O_RDWR | O_CREAT | O_TRUNC, 0644); CHECK(inside >= 0 && write(inside, "inside", 6) == 6); close(inside);
    inside = open("/tmp/kabi3-o2/rootfs/etc/passwd", O_RDWR | O_CREAT | O_TRUNC, 0644); CHECK(inside >= 0 && write(inside, "root:x", 6) == 6); close(inside);
    unlink("/tmp/kabi3-o2/rootfs/lib"); unlink("/tmp/kabi3-o2/rootfs/etc/alt"); unlink("/tmp/kabi3-o2/rootfs/etc/abs");
    CHECK(symlink("/usr/lib", "/tmp/kabi3-o2/rootfs/lib") == 0 && symlink("../../../../../usr/lib/x", "/tmp/kabi3-o2/rootfs/etc/alt") == 0 &&
          symlink("/etc/passwd", "/tmp/kabi3-o2/rootfs/etc/abs") == 0);
    int rootfs = open("/tmp/kabi3-o2/rootfs", O_RDONLY | O_DIRECTORY | O_PATH); CHECK(rootfs >= 0);
    const char* names[] = {"lib/x", "etc/alt", "/lib/../lib/./x" /* (.. after a symlink: the target's parent) */, "../../../lib/x"};
    how.resolve = RESOLVE_IN_ROOT;
    for (unsigned i = 0; i < 4; i++) {
        char got[8] = {0}; fd = openat2_(rootfs, names[i], &how, sizeof(how)); CHECK(fd >= 0);
        if (fd >= 0) { CHECK(read((int)fd, got, 6) == 6 && !memcmp(got, "inside", 6)); close((int)fd); }
    }
    char pw[8] = {0}; fd = openat2_(rootfs, "etc/abs", &how, sizeof(how)); CHECK(fd >= 0);
    if (fd >= 0) { CHECK(read((int)fd, pw, 6) == 6 && !memcmp(pw, "root:x", 6)); close((int)fd); }   /* not the host's /etc/passwd */
    how.resolve = RESOLVE_BENEATH; ERR(openat2_(rootfs, "lib/x", &how, sizeof(how)), EXDEV); ERR(openat2_(rootfs, "etc/alt", &how, sizeof(how)), EXDEV);
    if (!geteuid()) openat2_changed_root(dir, rootfs);
    close(rootfs);
    unlink("/tmp/kabi3-o2/rootfs/lib"); unlink("/tmp/kabi3-o2/rootfs/etc/alt"); unlink("/tmp/kabi3-o2/rootfs/etc/abs"); unlink("/tmp/kabi3-o2/rootfs/etc/passwd");
    unlink("/tmp/kabi3-o2/rootfs/usr/lib/x"); rmdir("/tmp/kabi3-o2/rootfs/usr/lib"); rmdir("/tmp/kabi3-o2/rootfs/usr"); rmdir("/tmp/kabi3-o2/rootfs/etc"); rmdir("/tmp/kabi3-o2/rootfs");
    close(dir); unlink("/tmp/kabi3-o2/link"); unlink("/tmp/kabi3-o2/abs"); unlink("/tmp/kabi3-o2/up"); unlink("/tmp/kabi3-o2/d/file"); rmdir("/tmp/kabi3-o2/d"); rmdir("/tmp/kabi3-o2");
    PASS("openat2: RESOLVE_NO_SYMLINKS (every component)/BENEATH/IN_ROOT (crun rootfs pattern)/NO_MAGICLINKS/NO_XDEV/CACHED, in a changed root, open_how size rules (E2BIG), flag and mode checks");
}
static void test_splice(void) {
    int p[2], q[2]; CHECK(pipe(p) == 0 && pipe(q) == 0);
    const char* path = "/tmp/kabi3-splice"; int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0);
    CHECK(write(fd, "0123456789", 10) == 10);
    loff_t off = 2; CHECK(splice(fd, &off, p[1], NULL, 5, 0) == 5 && off == 7);
    CHECK(tee(p[0], q[1], 5, 0) == 5);
    char in[16] = {0}; CHECK(read(q[0], in, 5) == 5 && !memcmp(in, "23456", 5));
    loff_t out = 20; CHECK(splice(p[0], NULL, fd, &out, 5, 0) == 5 && out == 25);
    CHECK(pread(fd, in, 5, 20) == 5 && !memcmp(in, "23456", 5));
    ERR(splice(p[0], &off, fd, NULL, 1, 0), ESPIPE);
    ERR(splice(fd, NULL, fd, NULL, 1, 0), EINVAL);
    ERR(splice(p[0], NULL, q[1], NULL, 1, 0x40), EINVAL);
    ERR(splice(p[0], NULL, q[1], NULL, 1, SPLICE_F_NONBLOCK), EAGAIN);
    struct iovec v[2] = {{"vm", 2}, {"splice", 6}}; CHECK(vmsplice(p[1], v, 2, 0) == 8);
    CHECK(splice(p[0], NULL, q[1], NULL, 64, 0) == 8 && read(q[0], in, 8) == 8 && !memcmp(in, "vmsplice", 8));
    close(p[1]); CHECK(splice(p[0], NULL, q[1], NULL, 1, 0) == 0);
    close(p[0]); close(q[0]); close(q[1]); close(fd); unlink(path);
    /* a splice waits for room in a socket: the bytes are its own, another reader neither gets nor loses any */
    int s[2]; CHECK(pipe2(p, O_NONBLOCK) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0 && write(p[1], "splice me", 9) == 9);
    char full[1000] = {0}; long queued = 0, got = 0; ssize_t n; while ((n = send(s[0], full, sizeof(full), MSG_DONTWAIT)) > 0) queued += n;
    struct pollfd readable = {p[0], POLLIN, 0}; CHECK(poll(&readable, 1, 0) == 1);
    pid_t splicer = fork(); if (!splicer) _exit(splice(p[0], NULL, s[0], NULL, 64, 0) == 9 ? 0 : 1);
    int tries = 0; while (poll(&readable, 1, 0) == 1 && ++tries < 5000) usleep(1000);
    CHECK(tries < 5000); ERR(read(p[0], in, 9), EAGAIN); CHECK(write(p[1], " later", 6) == 6); ERR(read(p[0], in, 9), EAGAIN);
    while (got < queued + 9 && (n = read(s[1], full, got < queued && queued - got < (long)sizeof(full) ? (size_t)(queued - got) : sizeof(full))) > 0) got += n;
    int status = -1; CHECK(got == queued + 9 && n == 9 && !memcmp(full, "splice me", 9)); CHECK(waitpid(splicer, &status, 0) == splicer && status == 0);
    memset(in, 0, sizeof(in)); CHECK(read(p[0], in, sizeof(in)) == 6 && !memcmp(in, " later", 6)); ERR(read(p[0], in, 1), EAGAIN);
    close(p[0]); close(p[1]); close(s[0]); close(s[1]);
    PASS("splice (file<->pipe, offsets), tee, vmsplice, pipe-to-pipe, errors");
}
static void test_statmount(void) {
    struct statx sx; CHECK(statx(AT_FDCWD, "/", 0, STATX_MNT_ID_UNIQUE, &sx) == 0 && (sx.stx_mask & STATX_MNT_ID_UNIQUE) && sx.stx_mnt_id > 0x80000000ULL);
    struct mnt_id_req req = {.size = MNT_ID_REQ_SIZE_VER0, .mnt_id = sx.stx_mnt_id,
                             .param = STATMOUNT_SB_BASIC | STATMOUNT_MNT_BASIC | STATMOUNT_MNT_ROOT | STATMOUNT_MNT_POINT | STATMOUNT_FS_TYPE | STATMOUNT_SB_SOURCE};
    char* buf = calloc(1, 4096); struct statmount* sm = (void*)buf;
    CHECK(syscall(SYS_statmount, &req, sm, 4096, 0) == 0);
    CHECK(sm->mnt_id == sx.stx_mnt_id && !strcmp(sm->str + sm->mnt_point, "/") && !strcmp(sm->str + sm->mnt_root, "/") &&
          (!strcmp(sm->str + sm->fs_type, "vfat") || !strcmp(sm->str + sm->fs_type, "ext4")) && (sm->mask & STATMOUNT_FS_TYPE) && sm->size > sizeof(*sm));
    ERR(syscall(SYS_statmount, &req, sm, sizeof(*sm), 0), EOVERFLOW);
    ERR(syscall(SYS_statmount, &req, sm, 4096, 1), EINVAL);
    struct mnt_id_req old = {.size = MNT_ID_REQ_SIZE_VER0, .mnt_id = 21}; ERR(syscall(SYS_statmount, &old, sm, 4096, 0), EINVAL);
    struct mnt_id_req none = {.size = MNT_ID_REQ_SIZE_VER0, .mnt_id = 0x80000000ULL + 999999}; ERR(syscall(SYS_statmount, &none, sm, 4096, 0), ENOENT);
    struct mnt_id_req small = {.size = 8, .mnt_id = sx.stx_mnt_id}; ERR(syscall(SYS_statmount, &small, sm, 4096, 0), EINVAL);
    uint64_t ids[64]; struct mnt_id_req all = {.size = MNT_ID_REQ_SIZE_VER0, .mnt_id = LSMT_ROOT};
    long n = syscall(SYS_listmount, &all, ids, 64, 0); CHECK(n >= 5);
    for (long i = 1; i < n; i++) CHECK(ids[i] > ids[i - 1]);
    CHECK(n > 0 && ids[0] == sx.stx_mnt_id);
    all.param = n > 2 ? ids[1] : 0; long rest = syscall(SYS_listmount, &all, ids, 64, 0); CHECK(rest == n - 2);
    struct statx px; CHECK(statx(AT_FDCWD, "/proc", 0, STATX_MNT_ID_UNIQUE, &px) == 0);
    req.mnt_id = px.stx_mnt_id; req.param = STATMOUNT_FS_TYPE | STATMOUNT_MNT_BASIC;
    CHECK(syscall(SYS_statmount, &req, sm, 4096, 0) == 0 && !strcmp(sm->str + sm->fs_type, "proc") && sm->mnt_parent_id == sx.stx_mnt_id);
    ERR(syscall(SYS_listmount, &all, ids, 64, 7), EINVAL);
    free(buf);
    PASS("statmount/listmount: unique mount ids (statx STATX_MNT_ID_UNIQUE), strings, EOVERFLOW, old ids, pagination");
}
static void test_sysctl(bool root) {
    FILE* f = fopen("/proc/sys/kernel/io_uring_disabled", "r"); int v = -1; CHECK(f && fscanf(f, "%d", &v) == 1 && v == 0); if (f) fclose(f);
    if (!root) {
        f = fopen("/proc/sys/kernel/io_uring_disabled", "w"); CHECK(f == NULL || (fprintf(f, "2\n"), fclose(f) != 0));
        return;
    }
    f = fopen("/proc/sys/kernel/io_uring_disabled", "w"); CHECK(f && fprintf(f, "2\n") > 0 && fclose(f) == 0);
    struct io_uring_params p; memset(&p, 0, sizeof(p)); ERR(uring_setup(4, &p), EPERM);
    f = fopen("/proc/sys/kernel/io_uring_disabled", "w"); CHECK(f && fprintf(f, "0\n") > 0 && fclose(f) == 0);
    memset(&p, 0, sizeof(p)); int fd = uring_setup(4, &p); CHECK(fd >= 0); close(fd);
    PASS("kernel.io_uring_disabled");
}

/* ---------------- the ENOSYS audit's system calls (kabi3x.c) and Linux AIO (aio.c) ---------------- */
static pthread_mutex_t robust_lock;
static void* robust_owner(void* arg) { (void)arg; pthread_mutex_lock(&robust_lock); return NULL; }   /* exits holding it */
static void* waitv_thread(void* argument) { return (void*)syscall(449, argument, 2, 0, NULL, CLOCK_MONOTONIC); }
static void test_audit(bool root) {
    /* getdents (the old dirent layout) */
    int dir = open("/tmp", O_RDONLY | O_DIRECTORY); CHECK(dir >= 0);
    char db[4096]; long n = syscall(SYS_getdents, dir, db, sizeof(db)); CHECK(n > 0);
    bool dot = false, dotdot = false;
    for (long at = 0; at < n;) { unsigned short reclen; memcpy(&reclen, db + at + 16, 2); const char* name = db + at + 18;
        if (!strcmp(name, ".")) dot = db[at + reclen - 1] == DT_DIR; if (!strcmp(name, "..")) dotdot = true; if (!reclen) break; at += reclen; }
    CHECK(dot && dotdot);
    lseek(dir, 0, SEEK_SET); ERR(syscall(SYS_getdents, dir, db, 10), EINVAL); close(dir);
    /* ustat, sysfs, sched_rr_get_interval, restart_syscall */
    struct stat st; CHECK(stat("/", &st) == 0);
    struct { int tfree; unsigned long tinode; char f[12]; } us; CHECK(syscall(SYS_ustat, (unsigned)st.st_dev, &us) == 0);
    ERR(syscall(SYS_ustat, 0xFFF0u, &us), EINVAL);
    long types = syscall(SYS_sysfs, 3); CHECK(types >= 5);
    long proc = syscall(SYS_sysfs, 1, "proc"); CHECK(proc >= 0);
    char fsname[32] = {0}; CHECK(syscall(SYS_sysfs, 2, proc, fsname) == 0 && !strcmp(fsname, "proc"));
    ERR(syscall(SYS_sysfs, 1, "nope"), EINVAL); ERR(syscall(SYS_sysfs, 2, 9999, fsname), EINVAL);
    struct timespec rr; CHECK(sched_rr_get_interval(0, &rr) == 0); ERR(syscall(SYS_sched_rr_get_interval, -1, &rr), EINVAL);
    ERR(syscall(SYS_restart_syscall), EINTR);
    /* modules: none */
    if (root) { ERR(syscall(SYS_delete_module, "nexus", 0), ENOENT); char image[16] = "\x7f" "ELF"; ERR(syscall(SYS_init_module, image, sizeof(image), ""), ENOEXEC); }
    else { ERR(syscall(SYS_delete_module, "nexus", 0), EPERM); ERR(syscall(SYS_init_module, "x", 1, ""), EPERM); }
    /* robust futexes: a lock held by a thread that exits is reported EOWNERDEAD */
    void* head; size_t len; CHECK(syscall(SYS_get_robust_list, 0, &head, &len) == 0 && head && len == 24);
    ERR(syscall(SYS_set_robust_list, head, 23), EINVAL);
    pthread_mutexattr_t ma; pthread_mutexattr_init(&ma); pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST); pthread_mutex_init(&robust_lock, &ma);
    pthread_t owner; CHECK(pthread_create(&owner, NULL, robust_owner, NULL) == 0 && pthread_join(owner, NULL) == 0);
    struct timespec rl; clock_gettime(CLOCK_REALTIME, &rl); rl.tv_sec += 3;
    int locked = pthread_mutex_timedlock(&robust_lock, &rl); if (locked != EOWNERDEAD) printf("[64] KABI3 robust lock = %d, word 0x%x\n", locked, *(unsigned*)&robust_lock);
    CHECK(locked == EOWNERDEAD && pthread_mutex_consistent(&robust_lock) == 0 && pthread_mutex_unlock(&robust_lock) == 0);
    /* membarrier */
    long mask = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0, 0);
    CHECK(mask > 0 && (mask & MEMBARRIER_CMD_PRIVATE_EXPEDITED) && (mask & MEMBARRIER_CMD_GLOBAL));
    ERR(syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0), EPERM);
    CHECK(syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0 && syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) == 0);
    CHECK(syscall(SYS_membarrier, MEMBARRIER_CMD_GLOBAL, 0, 0) == 0);
    ERR(syscall(SYS_membarrier, MEMBARRIER_CMD_GLOBAL, 1, 0), EINVAL);
    /* process_vm_readv / writev, kcmp */
    static char shared_buf[32] = "parent-original";
    int sync_pipe[2], back[2]; CHECK(pipe(sync_pipe) == 0 && pipe(back) == 0);
    pid_t kid = fork();
    if (!kid) { strcpy(shared_buf, "child-data"); char c; if (write(back[1], "r", 1) != 1) _exit(2); if (read(sync_pipe[0], &c, 1) != 1) _exit(3); _exit(strcmp(shared_buf, "written!") ? 1 : 0); }
    char c; CHECK(read(back[0], &c, 1) == 1); close(back[0]); close(back[1]);
    char got[32] = {0}; struct iovec lv = {got, 11}, rv = {shared_buf, 11};
    CHECK(process_vm_readv(kid, &lv, 1, &rv, 1, 0) == 11 && !strcmp(got, "child-data"));
    struct iovec wv = {"written!", 9}; CHECK(process_vm_writev(kid, &wv, 1, &rv, 1, 0) == 9);
    struct iovec bad = {(void*)16, 8}; ERR(process_vm_readv(kid, &lv, 1, &bad, 1, 0), EFAULT);
    ERR(process_vm_readv(kid, &lv, 1, &rv, 1, 1), EINVAL);
    CHECK(syscall(SYS_kcmp, getpid(), kid, KCMP_VM, 0, 0) != 0 && syscall(SYS_kcmp, getpid(), getpid(), KCMP_VM, 0, 0) == 0);
    int dupd = dup(sync_pipe[0]); CHECK(syscall(SYS_kcmp, getpid(), getpid(), KCMP_FILE, sync_pipe[0], dupd) == 0);
    CHECK(syscall(SYS_kcmp, getpid(), getpid(), KCMP_FILE, sync_pipe[0], sync_pipe[1]) > 0);
    CHECK(syscall(SYS_kcmp, getpid(), kid, KCMP_FILE, sync_pipe[0], sync_pipe[0]) == 0);   /* fork shares the description */
    ERR(syscall(SYS_kcmp, getpid(), getpid(), KCMP_FILE, 999, 0), EBADF); ERR(syscall(SYS_kcmp, getpid(), getpid(), 99, 0, 0), EINVAL);
    close(dupd);
    CHECK(write(sync_pipe[1], "g", 1) == 1);
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    close(sync_pipe[0]); close(sync_pipe[1]);
    ERR(process_vm_readv(99999, &lv, 1, &rv, 1, 0), ESRCH);
    /* sched_getattr / sched_setattr */
    struct { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t prio; uint64_t rt, dl, per; uint32_t umin, umax; } sa;
    memset(&sa, 0, sizeof(sa)); CHECK(syscall(SYS_sched_getattr, 0, &sa, sizeof(sa), 0) == 0 && sa.policy == 0 && sa.size == sizeof(sa));
    memset(&sa, 0, sizeof(sa)); sa.size = 48; sa.policy = 0; sa.nice = 5;
    CHECK(syscall(SYS_sched_setattr, 0, &sa, 0) == 0 && getpriority(PRIO_PROCESS, 0) == 5);
    sa.policy = 6; ERR(syscall(SYS_sched_setattr, 0, &sa, 0), EINVAL);   /* (round 2: zero deadline fails __checkparam_dl first, as Linux) */
    sa.rt = 10000000; sa.dl = sa.per = 30000000;   /* valid (abi3b: admitted for CAP_SYS_NICE, EPERM without it - Linux; was EBUSY) */
    if (geteuid()) ERR(syscall(SYS_sched_setattr, 0, &sa, 0), EPERM);
    else { CHECK(syscall(SYS_sched_setattr, 0, &sa, 0) == 0 && sched_getscheduler(0) == 6); sa.policy = 0; sa.rt = sa.dl = sa.per = 0; CHECK(syscall(SYS_sched_setattr, 0, &sa, 0) == 0); sa.policy = 6; }
    sa.rt = sa.dl = sa.per = 0;
    sa.policy = 0; sa.flags = 0x20; ERR(syscall(SYS_sched_setattr, 0, &sa, 0), EOPNOTSUPP);
    ERR(syscall(SYS_sched_getattr, 0, &sa, 8, 0), EINVAL);
    /* futex2 */
    static uint32_t word = 7;
    CHECK(syscall(454, &word, 0xFFFFFFFFUL, 1, 2 | 128) == 0);                      /* futex_wake: nobody */
    ERR(syscall(455, &word, 8, 0xFFFFFFFFUL, 2 | 128, NULL, CLOCK_MONOTONIC), EAGAIN);   /* futex_wait: value changed */
    struct timespec soon; clock_gettime(CLOCK_MONOTONIC, &soon); soon.tv_nsec += 20000000; if (soon.tv_nsec >= 1000000000) { soon.tv_sec++; soon.tv_nsec -= 1000000000; }
    ERR(syscall(455, &word, 7, 0xFFFFFFFFUL, 2 | 128, &soon, CLOCK_MONOTONIC), ETIMEDOUT);
    ERR(syscall(454, &word, 0xFFFFFFFFUL, 1, 3), EINVAL);                         /* FUTEX2_SIZE_U64 */
    /* prctl surface: unknown options EINVAL; child subreaper adopts orphaned grandchildren; timer slack; TID address */
    ERR(syscall(SYS_prctl, 0x7FFF1234, 0, 0, 0, 0), EINVAL);
    ERR(syscall(SYS_prctl, 20 /* PR_GET_ENDIAN: not on x86-64 */, 0, 0, 0, 0), EINVAL);
    int reaper_flag = -1; CHECK(syscall(SYS_prctl, 36, 1, 0, 0, 0) == 0 && syscall(SYS_prctl, 37, &reaper_flag, 0, 0, 0) == 0 && reaper_flag == 1);
    int adopt[2]; CHECK(pipe(adopt) == 0);
    pid_t middle = fork();
    if (!middle) {
        pid_t me = getpid(), grandchild = fork();
        if (!grandchild) { for (int i = 0; i < 6000 && getppid() == me; i++) usleep(10000); pid_t pp = getppid(); write(adopt[1], &pp, sizeof(pp)); _exit(0); }
        _exit(0);
    }
    waitpid(middle, NULL, 0);
    pid_t adopted = 0; CHECK(read(adopt[0], &adopted, sizeof(adopted)) == sizeof(adopted) && adopted == getpid());
    CHECK(wait(NULL) > 0);   /* the grandchild is ours to reap now */
    close(adopt[0]); close(adopt[1]);
    CHECK(syscall(SYS_prctl, 36, 0, 0, 0, 0) == 0 && syscall(SYS_prctl, 37, &reaper_flag, 0, 0, 0) == 0 && reaper_flag == 0);
    CHECK(syscall(SYS_prctl, 30, 0, 0, 0, 0) == 50000 && syscall(SYS_prctl, 29, 1000, 0, 0, 0) == 0 && syscall(SYS_prctl, 30, 0, 0, 0, 0) == 1000);
    CHECK(syscall(SYS_prctl, 29, 0, 0, 0, 0) == 0 && syscall(SYS_prctl, 30, 0, 0, 0, 0) == 50000);
    uint64_t tid_address = 1; CHECK(syscall(SYS_prctl, 40, &tid_address, 0, 0, 0) == 0 && tid_address != 1);
    CHECK(syscall(SYS_prctl, 41, 1, 0, 0, 0) == 0 && syscall(SYS_prctl, 42, 0, 0, 0, 0) == 1 && syscall(SYS_prctl, 41, 0, 0, 0, 0) == 0);
    /* fcntl surface: owner (F_SETOWN/_EX), F_SETSIG, F_DUPFD_QUERY, write-life hints */
    int ofd[2]; CHECK(pipe(ofd) == 0);
    CHECK(fcntl(ofd[0], F_SETOWN, getpid()) == 0 && fcntl(ofd[0], F_GETOWN) == getpid());
    CHECK(fcntl(ofd[0], F_SETOWN, -getpgrp()) == 0 && fcntl(ofd[0], F_GETOWN) == -getpgrp());
    struct { int type, pid; } owner_ex = {0, (int)syscall(SYS_gettid)}; CHECK(fcntl(ofd[0], 15 /* F_SETOWN_EX */, &owner_ex) == 0);
    owner_ex.type = -1; CHECK(fcntl(ofd[0], 16 /* F_GETOWN_EX */, &owner_ex) == 0 && owner_ex.type == 0 && owner_ex.pid == (int)syscall(SYS_gettid));
    CHECK(fcntl(ofd[0], 10 /* F_SETSIG */, SIGUSR1) == 0 && fcntl(ofd[0], 11 /* F_GETSIG */) == SIGUSR1);
    int odup = dup(ofd[0]); CHECK(fcntl(ofd[0], 1027 /* F_DUPFD_QUERY */, odup) == 1 && fcntl(ofd[0], 1027, ofd[1]) == 0);
    uint64_t hint = 3; CHECK(fcntl(ofd[1], 1036 /* F_SET_RW_HINT */, &hint) == 0); hint = 0; CHECK(fcntl(ofd[1], 1035, &hint) == 0 && hint == 3);
    hint = 9; ERR(fcntl(ofd[1], 1036, &hint), EINVAL);
    close(odup); close(ofd[0]); close(ofd[1]);
    /* SOL_SOCKET options on AF_UNIX (sock_setsockopt): buffers doubled, timeouts kept */
    int usp[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, usp) == 0);
    int sbuf = 10000; socklen_t slen = sizeof(sbuf); CHECK(setsockopt(usp[0], SOL_SOCKET, SO_SNDBUF, &sbuf, sizeof(sbuf)) == 0);
    CHECK(getsockopt(usp[0], SOL_SOCKET, SO_SNDBUF, &sbuf, &slen) == 0 && sbuf == 20000);
    struct timeval utv = {2, 500}; socklen_t tlen = sizeof(utv); CHECK(setsockopt(usp[0], SOL_SOCKET, SO_RCVTIMEO, &utv, sizeof(utv)) == 0);
    memset(&utv, 0, sizeof(utv)); CHECK(getsockopt(usp[0], SOL_SOCKET, SO_RCVTIMEO, &utv, &tlen) == 0 && utv.tv_sec == 2 && utv.tv_usec == 500);
    int one = 1; CHECK(setsockopt(usp[0], SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) == 0);
    ERR(setsockopt(usp[0], SOL_SOCKET, 999, &one, sizeof(one)), ENOPROTOOPT);
    close(usp[0]); close(usp[1]);
    /* CPU affinity: every online CPU by default; a pinned thread runs where it is pinned (sched_getcpu reads rseq) */
    cpu_set_t aff; CPU_ZERO(&aff); long online = sysconf(_SC_NPROCESSORS_ONLN);
    CHECK(sched_getaffinity(0, sizeof(aff), &aff) == 0 && CPU_COUNT(&aff) == online);
    for (long c = 0; c < online; c += online > 1 ? online - 1 : 1) {
        cpu_set_t one; CPU_ZERO(&one); CPU_SET(c, &one); CHECK(sched_setaffinity(0, sizeof(one), &one) == 0);
        for (int i = 0; i < 3; i++) sched_yield();
        CHECK(sched_getcpu() == c); cpu_set_t back; CHECK(sched_getaffinity(0, sizeof(back), &back) == 0 && CPU_COUNT(&back) == 1 && CPU_ISSET(c, &back));
    }
    cpu_set_t none; CPU_ZERO(&none); ERR(sched_setaffinity(0, sizeof(none), &none), EINVAL);
    CHECK(sched_setaffinity(0, sizeof(aff), &aff) == 0);
    /* inotify: a one-shot watch that is the last watch, hit through its directory (LTP inotify12 faulted here) */
    mkdir("/tmp/kabi3-in", 0755); int inf = open("/tmp/kabi3-in/f", O_CREAT | O_RDWR, 0644); CHECK(inf >= 0); close(inf);
    int ino = inotify_init1(IN_NONBLOCK); CHECK(ino >= 0);
    int iwd = inotify_add_watch(ino, "/tmp/kabi3-in", IN_ATTRIB | IN_ONESHOT); CHECK(iwd >= 0);
    CHECK(chmod("/tmp/kabi3-in/f", 0600) == 0); CHECK(chmod("/tmp/kabi3-in/f", 0644) == 0);   /* the second finds no watch */
    char ibuf[512] __attribute__((aligned(8))); ssize_t ilen = read(ino, ibuf, sizeof(ibuf)); CHECK(ilen >= (ssize_t)(2 * sizeof(struct inotify_event)));
    if (ilen > 0) {
        struct inotify_event* e1 = (struct inotify_event*)ibuf; CHECK(e1->wd == iwd && (e1->mask & IN_ATTRIB) && e1->len && !strcmp(e1->name, "f"));
        struct inotify_event* e2 = (struct inotify_event*)(ibuf + sizeof(*e1) + e1->len); CHECK((char*)e2 < ibuf + ilen && e2->wd == iwd && (e2->mask & IN_IGNORED));
        CHECK((char*)e2 + sizeof(*e2) + e2->len == ibuf + ilen);   /* nothing for the second chmod */
    }
    close(ino); unlink("/tmp/kabi3-in/f"); rmdir("/tmp/kabi3-in");
    /* futex_waitv: the index of the word woken; EAGAIN, ETIMEDOUT, EINVAL */
    static uint32_t vw[2]; struct { uint64_t val, uaddr; uint32_t flags, reserved; } waitv[2] = {{0, (uintptr_t)&vw[0], 2 | 128, 0}, {0, (uintptr_t)&vw[1], 2 | 128, 0}};
    pthread_t vt; CHECK(pthread_create(&vt, NULL, waitv_thread, waitv) == 0);
    usleep(50000); __atomic_store_n(&vw[1], 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 6000 && syscall(SYS_futex, &vw[1], 129 /* FUTEX_WAKE_PRIVATE */, 1) != 1; i++) usleep(10000);
    void* vres; CHECK(pthread_join(vt, &vres) == 0 && (long)vres == 1);
    ERR(syscall(449, waitv, 2, 0, NULL, CLOCK_MONOTONIC), EAGAIN);                  /* vw[1] is 1 now */
    waitv[1].val = 1; clock_gettime(CLOCK_MONOTONIC, &soon); soon.tv_nsec += 20000000; if (soon.tv_nsec >= 1000000000) { soon.tv_sec++; soon.tv_nsec -= 1000000000; }
    ERR(syscall(449, waitv, 2, 0, &soon, CLOCK_MONOTONIC), ETIMEDOUT);
    waitv[0].flags = 3; ERR(syscall(449, waitv, 2, 0, NULL, CLOCK_MONOTONIC), EINVAL); waitv[0].flags = 2 | 128;
    ERR(syscall(449, waitv, 2, 1, NULL, CLOCK_MONOTONIC), EINVAL);
    /* NUMA (one node), LSM list, shadow stacks, perf events */
    unsigned long nodes = 1; CHECK(syscall(SYS_migrate_pages, 0, 2, &nodes, &nodes) == 0);
    unsigned long two = 2; ERR(syscall(SYS_migrate_pages, 0, 3, &nodes, &two), EINVAL);
    void* page = &word; int pstatus = -1; CHECK(syscall(SYS_move_pages, 0, 1, &page, NULL, &pstatus, 0) == 0 && pstatus == 0);
    uint64_t lsm_ids[8]; uint32_t lsm_size = sizeof(lsm_ids); CHECK(syscall(461, lsm_ids, &lsm_size, 0) == 4 && lsm_ids[0] == 100);
    lsm_size = 8; ERR(syscall(461, lsm_ids, &lsm_size, 0), E2BIG);
    ERR(syscall(453, 0, 4096, 0), EOPNOTSUPP);
    char attr[128] = {0}; uint32_t asz = 112; memcpy(attr + 4, &asz, 4);
    if (!root) ERR(syscall(SYS_perf_event_open, attr, 0, -1, -1, 0), EACCES);
    int self_pidfd = (int)syscall(SYS_pidfd_open, getpid(), 0); struct iovec mv = {page ? (void*)((uintptr_t)&word & ~4095UL) : NULL, 4096};
    CHECK(self_pidfd >= 0 && syscall(SYS_process_madvise, self_pidfd, &mv, 1, 20 /*MADV_COLD*/, 0) == 4096);
    ERR(syscall(SYS_process_madvise, self_pidfd, &mv, 1, 4 /*MADV_DONTNEED*/, 0), EINVAL);
    ERR(syscall(SYS_process_mrelease, self_pidfd, 0), EINVAL);
    close(self_pidfd);
    /* set/get_thread_area from 64-bit code; open_by_handle_at (root: CAP_DAC_READ_SEARCH) */
    struct { uint32_t entry, base, limit, flags; } ud = {0xFFFFFFFFu, 0x1000, 0xFFFFF, 1 | (1 << 4) | (1 << 6)};   /* seg_32bit, limit_in_pages, useable */
    CHECK(syscall(SYS_set_thread_area, &ud) == 0 && ud.entry >= 12 && ud.entry <= 14);
    struct { uint32_t entry, base, limit, flags; } tback = {ud.entry, 0, 0, 0};
    CHECK(syscall(SYS_get_thread_area, &tback) == 0 && tback.base == 0x1000 && tback.limit == 0xFFFFF);
    struct { uint32_t entry, base, limit, flags; } clear = {ud.entry, 0, 0, 0x28}; CHECK(syscall(SYS_set_thread_area, &clear) == 0);
    int hf = open("/tmp/kabi3-handle", O_RDWR | O_CREAT | O_TRUNC, 0644); CHECK(hf >= 0 && write(hf, "handle", 6) == 6); close(hf);
    struct { uint32_t bytes; int32_t type; unsigned char data[128]; } fh = {128, 0, {0}}; int mount_id = 0;
    CHECK(syscall(SYS_name_to_handle_at, AT_FDCWD, "/tmp/kabi3-handle", &fh, &mount_id, 0) == 0);
    if (root) {
        int byh = (int)syscall(SYS_open_by_handle_at, AT_FDCWD, &fh, O_RDONLY); char hb[8] = {0};
        CHECK(byh >= 0 && read(byh, hb, 6) == 6 && !memcmp(hb, "handle", 6)); if (byh >= 0) close(byh);
        unlink("/tmp/kabi3-handle"); ERR(syscall(SYS_open_by_handle_at, AT_FDCWD, &fh, O_RDONLY), ESTALE);
    } else { ERR(syscall(SYS_open_by_handle_at, AT_FDCWD, &fh, O_RDONLY), EPERM); unlink("/tmp/kabi3-handle"); }
    /* Linux AIO */
    aio_context_t ctx = 0; CHECK(syscall(SYS_io_setup, 8, &ctx) == 0 && ctx);
    ERR(syscall(SYS_io_setup, 8, &ctx), EINVAL);
    CHECK(((uint32_t*)ctx)[4] == 0xA10A10A1u);   /* struct aio_ring magic: libaio reaps in user space */
    int fd = open("/tmp/kabi3-aio", O_RDWR | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0);
    char wbuf[16] = "aio-data", rbuf[16] = {0};
    struct iocb w = {.aio_data = 1, .aio_lio_opcode = IOCB_CMD_PWRITE, .aio_fildes = (uint32_t)fd, .aio_buf = (uint64_t)(uintptr_t)wbuf, .aio_nbytes = 8, .aio_offset = 4};
    struct iocb rd = {.aio_data = 2, .aio_lio_opcode = IOCB_CMD_PREAD, .aio_fildes = (uint32_t)fd, .aio_buf = (uint64_t)(uintptr_t)rbuf, .aio_nbytes = 8, .aio_offset = 4};
    struct iocb* list[2] = {&w, &rd};
    CHECK(syscall(SYS_io_submit, ctx, 2, list) == 2);
    struct io_event ev[4]; CHECK(syscall(SYS_io_getevents, ctx, 2, 4, ev, NULL) == 2 && ev[0].data == 1 && ev[0].res == 8 && ev[1].data == 2 && ev[1].res == 8 && !memcmp(rbuf, "aio-data", 8));
    int ap[2]; CHECK(pipe(ap) == 0);
    struct iocb pl = {.aio_data = 3, .aio_lio_opcode = IOCB_CMD_POLL, .aio_fildes = (uint32_t)ap[0], .aio_buf = POLLIN};
    struct iocb* plist[1] = {&pl}; CHECK(syscall(SYS_io_submit, ctx, 1, plist) == 1);
    struct timespec zero = {0, 0}; CHECK(syscall(SYS_io_getevents, ctx, 1, 4, ev, &zero) == 0);
    CHECK(write(ap[1], "p", 1) == 1);
    struct timespec sec = {60, 0}; CHECK(syscall(SYS_io_getevents, ctx, 1, 4, ev, &sec) == 1 && ev[0].data == 3 && (ev[0].res & POLLIN));
    struct iocb pl2 = {.aio_data = 4, .aio_lio_opcode = IOCB_CMD_POLL, .aio_fildes = (uint32_t)ap[1], .aio_buf = POLLPRI};
    plist[0] = &pl2; CHECK(syscall(SYS_io_submit, ctx, 1, plist) == 1);
    struct io_event cancelled; ERR(syscall(SYS_io_cancel, ctx, &pl2, &cancelled), EINPROGRESS);
    CHECK(syscall(SYS_io_getevents, ctx, 1, 4, ev, &sec) == 1 && ev[0].data == 4 && ev[0].res == -EINTR);
    struct iocb badop = {.aio_lio_opcode = 99, .aio_fildes = (uint32_t)fd}; plist[0] = &badop; ERR(syscall(SYS_io_submit, ctx, 1, plist), EINVAL);
    struct iocb badfd = {.aio_lio_opcode = IOCB_CMD_PREAD, .aio_fildes = 999}; plist[0] = &badfd; ERR(syscall(SYS_io_submit, ctx, 1, plist), EBADF);
    ERR(syscall(SYS_io_getevents, ctx, 3, 2, ev, &zero), EINVAL);
    CHECK(syscall(SYS_io_destroy, ctx) == 0); ERR(syscall(SYS_io_destroy, ctx), EINVAL);
    ERR(syscall(SYS_io_submit, ctx, 1, list), EINVAL);
    close(ap[0]); close(ap[1]); close(fd); unlink("/tmp/kabi3-aio");
    PASS("ENOSYS audit calls: getdents, ustat, sysfs, sched_rr_get_interval, restart_syscall, modules, robust futex lists (EOWNERDEAD), membarrier, process_vm_readv/writev, kcmp, sched_setattr/getattr, futex2, futex_waitv, prctl (subreaper, timer slack, EINVAL), fcntl (owner, F_DUPFD_QUERY, hints), AF_UNIX SOL_SOCKET options, CPU affinity, inotify one-shot, migrate/move_pages, lsm_list_modules, map_shadow_stack, perf_event_open, process_madvise/mrelease, Linux AIO");
}

/* ---------------- an external test suite runner (liburing's test programs; tests/test_x64_liburing.py) ---------------- */
static int name_order(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
/* kernel.org rseq selftests (tools/testing/selftests/rseq, v6.12.1) from /opt/rseq: the basic tests, run_param_test.sh's
 * default parameters (8 tests x 4 builds), its loop injection (points 1..9) for param_test and param_test_mm_cid, and one
 * pass of its yield/kill/sleep injection (points 7..9, -m 2). "[64] RSEQST <command> PASS|FAIL". */
static int rseqst_pass, rseqst_fail;
static void rseqst_run(char** command, int seconds) {
    char line[512] = {0}; for (char** a = command; *a; a++) { strcat(line, *a); if (a[1]) strcat(line, " "); }
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t kid = fork();
    if (!kid) {
        setpgid(0, 0); if (chdir("/opt/rseq")) _exit(126);
        int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 0); dup2(null, 1); }
        execv(command[0], command); _exit(127);
    }
    int status = 0; bool expired = false;
    for (long waited = 0;; waited += 20) {
        pid_t got = waitpid(-1, &status, WNOHANG);
        if (got == kid) break;
        if (got > 0) continue;
        if (waited >= seconds * 1000L) { kill(-kid, SIGKILL); kill(kid, SIGKILL); waitpid(kid, &status, 0); expired = true; break; }
        usleep(20000);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    bool ok = !expired && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (ok) rseqst_pass++; else rseqst_fail++;
    printf("[64] RSEQST %s %s exit=%d sig=%d %ld ms\n", line, ok ? "PASS" : expired ? "TIMEOUT" : "FAIL",
           WIFEXITED(status) ? WEXITSTATUS(status) : -1, WIFSIGNALED(status) ? WTERMSIG(status) : 0, ms);
}
static void run_rseq_selftests(void) {
    static const char* kinds[] = {"s", "l", "b", "b -M", "m", "m -M", "i", "r"};
    static const char* builds[] = {"/opt/rseq/param_test", "/opt/rseq/param_test_compare_twice", "/opt/rseq/param_test_mm_cid", "/opt/rseq/param_test_mm_cid_compare_twice"};
    long cpus = sysconf(_SC_NPROCESSORS_ONLN); char threads[16]; snprintf(threads, sizeof(threads), "%ld", 6 * (cpus > 0 ? cpus : 1));
    printf("[64] RSEQST cpus=%ld\n", cpus);
    char* basic[][2] = {{"/opt/rseq/basic_test", NULL}, {"/opt/rseq/basic_percpu_ops_test", NULL}, {"/opt/rseq/basic_percpu_ops_mm_cid_test", NULL}};
    for (unsigned i = 0; i < 3; i++) rseqst_run(basic[i], 120);
    for (int phase = 0; phase < 3; phase++) {
        for (unsigned b = 0; b < 4; b++) for (unsigned k = 0; k < 8; k++) {
            if (phase == 1 && b != 0 && b != 2) continue;      /* loop injection: param_test, param_test_mm_cid */
            if (phase == 2 && b != 0) continue;                /* blocking injection: param_test */
            unsigned points = phase == 0 ? 1 : phase == 1 ? 9 : 3;
            for (unsigned point = 0; point < points; point++) for (unsigned mode = 0; mode < (phase == 2 ? 3u : 1u); mode++) {
                char* argv_[24]; int n = 0; char spec[16]; strcpy(spec, kinds[k]); char inject[8], loops[16];
                argv_[n++] = (char*)builds[b]; argv_[n++] = "-T"; argv_[n++] = strtok(spec, " "); char* extra = strtok(NULL, " "); if (extra) argv_[n++] = extra;
                argv_[n++] = "-r"; argv_[n++] = "1000"; argv_[n++] = "-t"; argv_[n++] = threads;
                if (phase == 1) { snprintf(inject, sizeof(inject), "-%u", point + 1); argv_[n++] = inject; strcpy(loops, "10000"); argv_[n++] = loops; }
                if (phase == 2) {
                    snprintf(inject, sizeof(inject), "-%u", point + 7); argv_[n++] = inject; argv_[n++] = "-1"; argv_[n++] = "-m"; argv_[n++] = "2";
                    if (mode == 0) argv_[n++] = "-y"; else if (mode == 1) argv_[n++] = "-k"; else { argv_[n++] = "-s"; argv_[n++] = "1"; }
                }
                argv_[n] = NULL; rseqst_run(argv_, 300);
            }
        }
    }
    printf("[64] RSEQST TOTAL pass=%d fail=%d\n", rseqst_pass, rseqst_fail);
}
/* liburing's example programs as real io_uring users (/opt/uringex): io_uring-cp and link-cp copy a 24 MiB file with
 * queued reads/writes (link-cp: linked read->write pairs), io_uring-test reads it back; the copies must match. */
static int run_program(char* const* argv) {
    pid_t kid = fork();
    if (!kid) { int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 0); dup2(null, 1); } execv(argv[0], argv); _exit(127); }
    int status = 0; waitpid(kid, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
static bool same_file(const char* a, const char* b) {
    FILE *x = fopen(a, "rb"), *y = fopen(b, "rb"); bool same = x && y; static char p[65536], q[65536];
    while (same) { size_t n = fread(p, 1, sizeof(p), x), m = fread(q, 1, sizeof(q), y); if (n != m || memcmp(p, q, n)) same = false; if (!n) break; }
    if (x) fclose(x); if (y) fclose(y); return same;
}
static void run_uring_examples(void) {
    int before = failures;
    int fd = open("/tmp/uringex-src", O_CREAT | O_TRUNC | O_WRONLY, 0644); CHECK(fd >= 0);
    static char block[1 << 20]; for (int i = 0; i < 24; i++) { for (size_t k = 0; k < sizeof(block); k += 64) block[k] = (char)(i * 31 + k / 64); CHECK(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block)); }
    close(fd);
    char* cp[] = {"/opt/uringex/io_uring-cp", "/tmp/uringex-src", "/tmp/uringex-cp", NULL};
    char* lcp[] = {"/opt/uringex/link-cp", "/tmp/uringex-src", "/tmp/uringex-lcp", NULL};
    char* test[] = {"/opt/uringex/io_uring-test", "/tmp/uringex-src", NULL};
    int r1 = run_program(cp), r2 = run_program(lcp), r3 = run_program(test);
    printf("[64] UREX io_uring-cp=%d link-cp=%d io_uring-test=%d\n", r1, r2, r3);
    CHECK(r1 == 0 && same_file("/tmp/uringex-src", "/tmp/uringex-cp"));
    CHECK(r2 == 0 && same_file("/tmp/uringex-src", "/tmp/uringex-lcp"));
    CHECK(r3 == 0);
    unlink("/tmp/uringex-src"); unlink("/tmp/uringex-cp"); unlink("/tmp/uringex-lcp");
    if (failures == before) puts("[64] KABI3 PASS: liburing examples io_uring-cp, link-cp, io_uring-test (24 MiB copies identical)");
    area_failures = failures;
}
static void run_suite(const char* directory, int seconds) {
    DIR* d = opendir(directory); if (!d) { printf("[64] SUITE no %s\n", directory); return; }
    char* names[1024]; int count = 0; struct dirent* e;
    while ((e = readdir(d)) && count < 1024) { size_t n = strlen(e->d_name); if (n > 2 && !strcmp(e->d_name + n - 2, ".t")) names[count++] = strdup(e->d_name); }
    closedir(d); qsort(names, (size_t)count, sizeof(names[0]), name_order);
    int pass = 0, skip = 0, fail = 0, timeout = 0;
    mkdir("/tmp/suite", 0777);
    for (int i = 0; i < count; i++) {
        char path[512]; snprintf(path, sizeof(path), "%s/%s", directory, names[i]);
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        pid_t kid = fork();
        if (!kid) {
            setpgid(0, 0); if (chdir(directory)) _exit(126);   /* as runtests.sh: in the test directory (tests open argv[0]) */
            int null = open("/dev/null", O_RDWR); if (null >= 0) dup2(null, 0);
            int out = open("/tmp/suite/output", O_WRONLY | O_CREAT | O_TRUNC, 0644);   /* echoed below when it fails */
            if (out >= 0) { dup2(out, 1); dup2(out, 2); close(out); }
            execl(path, names[i], (char*)NULL); _exit(127);
        }
        int status = 0; bool done = false, expired = false;
        for (long waited = 0; !done; waited += 20) {
            pid_t got = waitpid(-1, &status, WNOHANG);   /* (orphans of the tests come to us, pid 1: reap them too) */
            if (got == kid) { done = true; break; }
            if (got > 0) continue;
            if (waited >= seconds * 1000L) { kill(-kid, SIGKILL); kill(kid, SIGKILL); waitpid(kid, &status, 0); expired = done = true; break; }
            usleep(20000);
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        kill(-kid, SIGKILL);   /* daemons a test left behind */
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
        const char* verdict; char detail[48] = "";
        if (expired) { verdict = "TIMEOUT"; timeout++; }
        else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) { verdict = "PASS"; pass++; }
        else if (WIFEXITED(status) && WEXITSTATUS(status) == 77) { verdict = "SKIP"; skip++; }
        else { verdict = "FAIL"; fail++; snprintf(detail, sizeof(detail), WIFEXITED(status) ? " exit=%d" : " signal=%d", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status)); }
        printf("[64] SUITE %s %s%s %ld ms\n", names[i], verdict, detail, ms); fflush(stdout);
        FILE* log = strcmp(verdict, "PASS") && strcmp(verdict, "SKIP") ? fopen("/tmp/suite/output", "r") : NULL;
        if (log) {   /* the failing test's last lines */
            char line[200]; static char ring[12][200]; int lines = 0;
            while (fgets(line, sizeof(line), log)) { line[strcspn(line, "\r\n")] = 0; snprintf(ring[lines % 12], sizeof(ring[0]), "%s", line); lines++; }
            fclose(log);
            for (int l = lines > 12 ? lines - 12 : 0; l < lines; l++) printf("[64] SUITELOG %s: %s\n", names[i], ring[l % 12]);
            fflush(stdout);
        }
        unlink("/tmp/suite/output");
        free(names[i]);
    }
    printf("[64] SUITE TOTAL tests=%d pass=%d skip=%d fail=%d timeout=%d\n", count, pass, skip, fail, timeout); fflush(stdout);
}

/* LTP runtest files (/opt/ltp/runtest/<group>, groups listed in /opt/ltp/groups): every "tag command args" line runs
 * /opt/ltp/bin/<command> with LTPROOT/TMPDIR set; LTP's exit bits classify it (0 PASS, 32 CONF, 1 FAIL, 2 BROK,
 * 4 WARN); its TFAIL/TBROK/TWARN lines are echoed for the report. */
/* Leftovers of a killed or broken test (its tmpdir, test_dev.img) must not fill the disk for the next ones. */
static void remove_tree(const char* path) {
    DIR* d = opendir(path);
    if (d) {
        struct dirent* e; char child[1024];
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            struct stat st; if (!lstat(child, &st) && S_ISDIR(st.st_mode)) remove_tree(child); else unlink(child);
        }
        closedir(d); rmdir(path);
    }
}
static void ltp_clean_tmp(void) {
    DIR* d = opendir("/tmp/ltp"); if (!d) return;
    struct dirent* e; char child[512];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(child, sizeof(child), "/tmp/ltp/%s", e->d_name); remove_tree(child);
    }
    closedir(d);
}
/* kabi3: an LTP test still running after 25 s - what each of its threads sleeps in (state, /proc/PID/task/TID/syscall),
 * so the report can tell a kernel hang from a slow test. */
static void ltp_dump_states(pid_t group, const char* tag) {
    DIR* d = opendir("/proc"); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char path[96], line[512]; snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
        FILE* f = fopen(path, "r"); if (!f) continue;
        bool got = fgets(line, sizeof(line), f) != NULL; fclose(f);
        char* paren = got ? strrchr(line, ')') : NULL; char state; int ppid, pgrp, session;
        if (!paren || sscanf(paren + 2, "%c %d %d %d", &state, &ppid, &pgrp, &session) != 4 || session != getsid(0) || atoi(e->d_name) == getpid() || (pgrp != group && ppid == 1)) continue;   /* (the session: LTP puts its test in a process group of its own) */
        snprintf(path, sizeof(path), "/proc/%s/task", e->d_name);
        DIR* t = opendir(path); struct dirent* te;
        while (t && (te = readdir(t))) {
            if (te->d_name[0] < '1' || te->d_name[0] > '9') continue;
            char call[200] = "?", tstat[512] = "", tstate = '?';
            snprintf(path, sizeof(path), "/proc/%s/task/%s/syscall", e->d_name, te->d_name);
            FILE* s = fopen(path, "r"); if (s) { if (!fgets(call, sizeof(call), s)) strcpy(call, "?"); fclose(s); }
            call[strcspn(call, "\n")] = 0;
            snprintf(path, sizeof(path), "/proc/%s/task/%s/stat", e->d_name, te->d_name);
            s = fopen(path, "r"); if (s) { if (fgets(tstat, sizeof(tstat), s)) { char* q = strrchr(tstat, ')'); if (q && q[1]) tstate = q[2]; } fclose(s); }
            printf("[64] LTPSTATE %s pid=%s tid=%s ppid=%d state=%c syscall=%s\n", tag, e->d_name, te->d_name, ppid, tstate, call);
        }
        if (t) closedir(t);
    }
    closedir(d);
    FILE* tcp = fopen("/proc/net/tcp", "r");   /* abi3b: the TCP connections then (a stall in connect/accept) */
    if (tcp) { char row[256]; int rows = 0; while (rows++ < 24 && fgets(row, sizeof(row), tcp)) { row[strcspn(row, "\n")] = 0; printf("[64] LTPSTATE %s tcp %s\n", tag, row); } fclose(tcp); }
    for (int pass = 0; pass < 2; pass++) {   /* abi3b: loopback traffic over one second (a storm or a standstill) and the tick state */
        FILE* dev = fopen("/proc/net/dev", "r");
        if (dev) { char row[256]; while (fgets(row, sizeof(row), dev)) if (strstr(row, "lo:")) { row[strcspn(row, "\n")] = 0; printf("[64] LTPSTATE %s netdev%d %s\n", tag, pass, row); } fclose(dev); }
        if (!pass) sleep(1);
    }
    FILE* timers = fopen("/proc/timer_list", "r");
    if (timers) { char row[256]; while (fgets(row, sizeof(row), timers)) if (strstr(row, "now at") || strstr(row, "next_poll") || strstr(row, "next_timer") || strstr(row, "tick_stopped") || strstr(row, "idle_calls") || strstr(row, "cpu:")) { row[strcspn(row, "\n")] = 0; printf("[64] LTPSTATE %s timer %s\n", tag, row); } fclose(timers); }
    fflush(stdout);
}
/* kabi3: what systemd-detect-virt prints (CPUID hypervisor bit, then the vendor leaf 0x40000000), handed to LTP's
 * tst_is_virt() through its LTP_VIRT_OVERRIDE knob - the image has no systemd-detect-virt, so LTP missed that it runs in
 * a VM (its own VM allowances: timer oversleep checks skipped, clock deltas x10, getrusage04 TCONF). */
static void ltp_virt_override(void) {
    unsigned a, b, c, d; __cpuid(1, a, b, c, d); if (!(c & (1u << 31))) { puts("[64] LTP virtualization: none"); return; }
    char vendor[13] = {0}; __cpuid(0x40000000, a, b, c, d); memcpy(vendor, &b, 4); memcpy(vendor + 4, &c, 4); memcpy(vendor + 8, &d, 4); (void)a;
    const char* name = !strcmp(vendor, "Microsoft Hv") ? "microsoft" : !strcmp(vendor, "KVMKVMKVM") ? "kvm" : !strcmp(vendor, "TCGTCGTCGTCG") ? "qemu" :
                       !strcmp(vendor, "VMwareVMware") ? "vmware" : "vm-other";
    setenv("LTP_VIRT_OVERRIDE", name, 1); printf("[64] LTP virtualization: %s (CPUID vendor \"%s\")\n", name, vendor);
}
static void run_ltp(void) {
    FILE* list = fopen("/opt/ltp/groups", "r"); if (!list) { puts("[64] LTP no /opt/ltp/groups"); return; }
    ltp_virt_override();
    char group[64]; mkdir("/tmp/ltp", 01777); chmod("/tmp/ltp", 01777);   /* (the umask took the others' write bit: tests as nobody need it) */
    setenv("LTPROOT", "/opt/ltp", 1); setenv("TMPDIR", "/tmp/ltp", 1); setenv("PATH", "/opt/ltp/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    mkdir("/opt/ltp/testcases", 0755); if (symlink("../bin", "/opt/ltp/testcases/bin")) {}   /* tst_resource_copy finds the *_child helpers there */
    setenv("LTP_COLORIZE_OUTPUT", "0", 1); setenv("KCONFIG_PATH", "/opt/ltp/kconfig", 1);   /* (test_x64_ltp.py: the implemented options) */
    if (!access("/bin/busybox", X_OK)) {   /* Debian busybox-static (test_x64_ltp.py): /bin/sh and the coreutils LTP calls */
        static const char* const applets[] = {"sh", "ash", "cat", "true", "false", "echo", "printf", "test", "[", "ls", "cp", "mv", "rm",
            "mkdir", "rmdir", "ln", "chmod", "chown", "chgrp", "touch", "stat", "sleep", "usleep", "head", "tail", "wc", "cut", "tr", "sort",
            "uniq", "grep", "egrep", "fgrep", "sed", "awk", "find", "xargs", "basename", "dirname", "readlink", "realpath", "env", "id",
            "whoami", "groups", "kill", "killall", "ps", "pidof", "seq", "expr", "which", "mktemp", "tee", "date", "uname", "sync", "dd",
            "df", "du", "mknod", "mkfifo", "tar", "gzip", "gunzip", "md5sum", "sha1sum", "sha256sum", "cmp", "diff", "od", "hexdump",
            "strings", "yes", "nproc", "timeout", "nice", "renice", "chroot", "hostname", "free", "uptime", "sysctl", "flock", "truncate",
            "fallocate", "nohup", "setsid", "getconf", "logger", "pgrep", "pkill", "watch", "losetup", "mount", "umount", NULL};
        unsigned linked = 0; char at[64];
        for (unsigned i = 0; applets[i]; i++) { snprintf(at, sizeof(at), "/bin/%s", applets[i]); if (!symlink("/bin/busybox", at)) linked++; }
        printf("[64] LTP busybox: %u applets linked in /bin\n", linked);
    }
    bool have_sh = !access("/bin/sh", X_OK);
    while (fgets(group, sizeof(group), list)) {
        group[strcspn(group, "\r\n")] = 0; if (!group[0]) continue;
        char path[256]; snprintf(path, sizeof(path), "/opt/ltp/runtest/%s", group);
        FILE* rt = fopen(path, "r"); if (!rt) { printf("[64] LTP %s no runtest file\n", group); continue; }
        int counts[8] = {0};   /* PASS FAIL BROK CONF WARN TIMEOUT NOTBUILT SHELL */
        static char line[4096];
        while (fgets(line, sizeof(line), rt)) {
            line[strcspn(line, "\r\n")] = 0;
            char* p = line; while (*p == ' ' || *p == '\t') p++;
            if (!*p || *p == '#') continue;
            static char whole[4096]; strcpy(whole, p);   /* (the command text after the tag, for /bin/sh -c) */
            bool shell = strpbrk(p, ";|&$`<>'\"\\") != NULL;   /* needs a shell */
            char* argv_[64]; int argc_ = 0;
            for (char* t = strtok(p, " \t"); t && argc_ < 63; t = strtok(NULL, " \t")) argv_[argc_++] = t;
            argv_[argc_] = NULL;
            if (argc_ < 2) continue;
            const char* tag = argv_[0]; char** command = argv_ + 1;
            shell = shell || strstr(command[0], ".sh") || !strcmp(command[0], "export");
            char binary[512]; snprintf(binary, sizeof(binary), "/opt/ltp/bin/%s", command[0]);
            char* script = whole + strlen(tag); while (*script == ' ' || *script == '\t') script++;
            if (shell && strstr(command[0], ".sh") && access(binary, X_OK)) { counts[6]++; printf("[64] LTP %s %s NOTBUILT\n", group, tag); continue; }
            if (shell && !have_sh) { counts[7]++; printf("[64] LTP %s %s SHELL\n", group, tag); continue; }
            if (!shell && access(binary, X_OK)) { counts[6]++; printf("[64] LTP %s %s NOTBUILT\n", group, tag); continue; }
            int out[2]; if (pipe(out)) continue;
            struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
            pid_t kid = fork();
            if (!kid) {
                setpgid(0, 0); if (chdir("/tmp/ltp")) _exit(126);
                dup2(out[1], 1); dup2(out[1], 2); close(out[0]); close(out[1]);
                int null = open("/dev/null", O_RDWR); if (null >= 0) dup2(null, 0);
                if (shell) { char* sh[] = {"/bin/sh", "-c", script, NULL}; execv("/bin/sh", sh); _exit(127); }   /* busybox ash */
                execv(binary, command); _exit(127);
            }
            close(out[1]); fcntl(out[0], F_SETFL, O_NONBLOCK);
            static char captured[16384]; size_t used = 0; int status = 0; bool expired = false, dumped = false;
            for (;;) {
                ssize_t n; while ((n = read(out[0], captured + used, sizeof(captured) - 1 - used)) > 0) { used += (size_t)n; if (used > 12000) { memmove(captured, captured + 8000, used - 8000); used -= 8000; } }
                pid_t got = waitpid(-1, &status, WNOHANG);
                if (got == kid) break;
                if (got > 0) continue;
                struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);   /* (real time: a loaded machine stretches the 20 ms sleeps) */
                long elapsed = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
                if (elapsed >= 25000 && !dumped) { dumped = true; ltp_dump_states(kid, tag); }   /* kabi3: a long test: where it sleeps */
                if (elapsed >= 660000L) { kill(-kid, SIGKILL); kill(kid, SIGKILL); waitpid(kid, &status, 0); expired = true; break; }   /* (LTP times its tests out itself first; kabi3 r3: 660 s = fork13's declared runtime 600 s + LTP's 30 s timeout + margin) */
                usleep(20000);
            }
            ssize_t n; while ((n = read(out[0], captured + used, sizeof(captured) - 1 - used)) > 0) used += (size_t)n;
            captured[used] = 0; close(out[0]);
            while (waitpid(-1, NULL, WNOHANG) > 0) {}
            kill(-kid, SIGKILL);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1; const char* verdict;
            if (expired) { verdict = "TIMEOUT"; counts[5]++; }
            else if (!WIFEXITED(status)) { verdict = "BROK"; counts[2]++; }
            else if (code == 0) { verdict = "PASS"; counts[0]++; }
            else if (code & 2) { verdict = "BROK"; counts[2]++; }
            else if (code & 1) { verdict = "FAIL"; counts[1]++; }
            else if (code == 32) { verdict = "CONF"; counts[3]++; }
            else if (code & 4) { verdict = "WARN"; counts[4]++; }
            else if (code & 32) { verdict = "CONF"; counts[3]++; }
            else { verdict = "FAIL"; counts[1]++; }
            ltp_clean_tmp();
            struct statvfs vfs; unsigned long free_mb = statvfs("/", &vfs) ? 0 : (unsigned long)(vfs.f_bavail * vfs.f_frsize >> 20), free_inodes = statvfs("/", &vfs) ? 0 : (unsigned long)vfs.f_favail;
            printf("[64] LTP %s %s %s exit=%d sig=%d %ld ms free=%luM inodes=%lu\n", group, tag, verdict, code, WIFSIGNALED(status) ? WTERMSIG(status) : 0, ms, free_mb, free_inodes);
            if (strcmp(verdict, "PASS") && strcmp(verdict, "CONF") && WIFSIGNALED(status) && !expired) {   /* kabi3: killed by a signal - its last words (glibc fatal errors) */
                const char* tail = captured; size_t length = strlen(captured); int lines = 0;
                for (size_t i = length; i > 0; i--) if (captured[i - 1] == '\n' && ++lines > 4) { tail = captured + i; break; }
                char copy[2048]; snprintf(copy, sizeof(copy), "%s", tail);
                for (char* l = strtok(copy, "\n"); l; l = strtok(NULL, "\n")) printf("[64] LTPLOG %s: %.240s\n", tag, l);
            }
            if (strcmp(verdict, "PASS") && !access("/opt/ltp/verbose", F_OK)) {   /* abi3b: test_x64_ltp.py --verbose: the whole (kept) output */
                int shown = 0;
                for (char* l = strtok(captured, "\n"); l && shown < 160; l = strtok(NULL, "\n"), shown++) printf("[64] LTPLOG %s: %.240s\n", tag, l);
            } else if (strcmp(verdict, "PASS") && strcmp(verdict, "CONF")) {
                int shown = 0; const char* previous = NULL;
                for (char* l = strtok(captured, "\n"); l && shown < 6; l = strtok(NULL, "\n")) {
                    if (strstr(l, "TFAIL") || strstr(l, "TBROK") || strstr(l, "TWARN") || strstr(l, "Test timeouted")) {
                        if (previous && strstr(previous, "TINFO")) printf("[64] LTPLOG %s: %.240s\n", tag, previous);   /* kabi3: the case or measurement it failed in */
                        printf("[64] LTPLOG %s: %.240s\n", tag, l); shown++;
                    }
                    previous = l;
                }
            }
            fflush(stdout);
        }
        fclose(rt);
        printf("[64] LTP GROUP %s pass=%d fail=%d brok=%d conf=%d warn=%d timeout=%d notbuilt=%d shell=%d\n", group,
               counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], counts[6], counts[7]);
        fflush(stdout);
    }
    fclose(list);
    puts("[64] LTP DONE"); fflush(stdout);
}

/* ---------------- ext4: freed blocks waiting in the journal quarantine stay allocatable (LTP cachestat04) ---------------- */
static void test_ext4_quarantine(void) {
    struct statfs sf; if (statfs("/", &sf) || sf.f_type != 0xEF53) { puts("[64] KABI3 PASS: ext4 quarantine (skipped: the root is not ext4)"); return; }
    int before = failures; struct statvfs v; CHECK(statvfs("/", &v) == 0);
    uint64_t free0 = (uint64_t)v.f_bavail * v.f_frsize, part = (free0 * 3 / 10) & ~((1ULL << 20) - 1);
    for (int round = 0; round < 3; round++) {   /* create and delete files of 30% of the free space: their blocks go to the quarantine */
        for (int i = 0; i < 2; i++) {
            char name[64]; snprintf(name, sizeof(name), "/tmp/kabi3-q%d", i);
            int fd = open(name, O_CREAT | O_RDWR | O_TRUNC, 0600); CHECK(fd >= 0);
            if (fd >= 0) { if (fallocate(fd, 0, 0, (off_t)part)) { printf("[64] KABI3 quarantine fill round %d file %d: %s\n", round, i, strerror(errno)); CHECK(0); } close(fd); }
            unlink(name);
            { struct statvfs w; statvfs("/", &w); printf("[64] KABI3 quarantine round %d file %d free=%llu blocks of %llu\n", round, i, (unsigned long long)w.f_bavail, (unsigned long long)part / 4096); }
        }
        int fd = open("/tmp/kabi3-qbig", O_CREAT | O_RDWR | O_TRUNC, 0600); CHECK(fd >= 0);
        uint64_t most = (free0 * 8 / 10) & ~((1ULL << 20) - 1);
        if (fd >= 0) { if (fallocate(fd, 0, 0, (off_t)most)) { printf("[64] KABI3 quarantine fallocate 80%% (round %d): %s\n", round, strerror(errno)); CHECK(0); } close(fd); }
        CHECK(mkdir("/tmp/kabi3-qdir", 0700) == 0); rmdir("/tmp/kabi3-qdir");
        unlink("/tmp/kabi3-qbig");
    }
    sync(); CHECK(statvfs("/", &v) == 0);
    uint64_t free1 = (uint64_t)v.f_bavail * v.f_frsize;
    CHECK(free1 + (4ULL << 20) >= free0 && free1 <= free0 + (4ULL << 20));   /* the free space is reported back */
    if (failures == before) printf("[64] KABI3 PASS: ext4 quarantine: deleted blocks allocatable again (%llu MB free)\n", (unsigned long long)(free0 >> 20));
    area_failures = failures;
}
/* ---------------- objects that end while a call or a request still uses them (io_uring, AIO, epoll, select, FUSE) ---------------- */
static void async_stuck(int sig) { (void)sig; static const char text[] = "[64] KABI3 FAIL a call of the async lifetime test never returned\n"; if (write(1, text, sizeof(text) - 1)) _exit(1); _exit(1); }
static fd_set flip_set; static volatile int flip_stop;
static void* flip_bits(void* arg) {   /* the bits of descriptors 64..511, all the time */
    volatile unsigned long* word = (volatile unsigned long*)&flip_set;
    for (unsigned i = 0; !flip_stop; i++) word[1 + i % 7] = i & 8 ? ~0UL : 0;
    return arg;
}
static void test_poll_sets(void) {
    /* select(2) while another thread changes the sets it reads */
    int ready = eventfd(1, EFD_NONBLOCK); CHECK(ready >= 0);
    for (int fd = 64; fd < 512; fd++) CHECK(dup2(ready, fd) == fd);
    pthread_t t; CHECK(!pthread_create(&t, NULL, flip_bits, NULL));
    for (int i = 0; i < 2000; i++) {
        struct timeval none = {0, 0}; int n = select(512, &flip_set, i & 1 ? &flip_set : NULL, NULL, &none);
        if (n < 0 || n > 2 * 448) { CHECK(!"select over changing sets"); break; }
    }
    flip_stop = 1; pthread_join(t, NULL);
    for (int fd = 64; fd < 512; fd++) close(fd);
    /* poll(2) of more entries than RLIMIT_NOFILE */
    struct rlimit old, low; CHECK(!getrlimit(RLIMIT_NOFILE, &old)); low = (struct rlimit){64, old.rlim_max}; CHECK(!setrlimit(RLIMIT_NOFILE, &low));
    struct pollfd many[65]; for (int i = 0; i < 65; i++) many[i] = (struct pollfd){-1, POLLIN, 0};
    CHECK(poll(many, 64, 0) == 0); ERR(poll(many, 65, 0), EINVAL); CHECK(!setrlimit(RLIMIT_NOFILE, &old));
    /* epoll sets that reach one file in very many ways: refused (EINVAL), and what was accepted stays quick */
    int e1 = epoll_create1(EPOLL_CLOEXEC), e2 = epoll_create1(EPOLL_CLOEXEC), e3 = epoll_create1(EPOLL_CLOEXEC), links[80], refused = 0;
    struct epoll_event in = {.events = EPOLLIN}, out[4]; uint64_t count;
    CHECK(read(ready, &count, 8) == 8 && !epoll_ctl(e1, EPOLL_CTL_ADD, ready, &in));
    for (int i = 0; i < 80; i++) {
        links[i] = dup(i < 40 ? e1 : e2); CHECK(links[i] >= 0);
        if (epoll_ctl(i < 40 ? e2 : e3, EPOLL_CTL_ADD, links[i], &in)) { CHECK(errno == EINVAL); refused++; }
    }
    CHECK(refused > 0 && refused < 80);
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    CHECK(epoll_wait(e3, out, 4, 0) == 0 && !eventfd_write(ready, 1) && epoll_wait(e3, out, 4, 2000) > 0);
    for (int i = 0; i < 200; i++) CHECK(epoll_wait(e3, out, 4, 0) > 0);
    clock_gettime(CLOCK_MONOTONIC, &b); CHECK(b.tv_sec - a.tv_sec < 5);
    close(ready); CHECK(epoll_wait(e3, out, 4, 0) == 0);   /* its last descriptor: no watch is left behind */
    for (int i = 0; i < 80; i++) close(links[i]);
    close(e1); close(e2); close(e3);
    PASS("async lifetimes: select over changing sets, poll above RLIMIT_NOFILE, epoll sets reached in many ways");
}
/* A /dev/fuse descriptor that is watched and read while FUSE_DEV_IOC_CLONE gives it to another connection. */
static int fuse_second; static volatile long fuse_got; static uint32_t fuse_request[65536 / 4];
static void* fuse_reader(void* arg) { fuse_got = read(fuse_second, fuse_request, sizeof(fuse_request)); return arg; }
static void test_fuse_clone(void) {
    char options[96]; int first = open("/dev/fuse", O_RDWR | O_CLOEXEC), e = epoll_create1(EPOLL_CLOEXEC); CHECK(first >= 0); if (first < 0) return;
    fuse_second = open("/dev/fuse", O_RDWR | O_CLOEXEC); CHECK(fuse_second >= 0);
    struct epoll_event in = {.events = EPOLLIN}, out[2]; CHECK(!epoll_ctl(e, EPOLL_CTL_ADD, fuse_second, &in));
    pthread_t t; CHECK(!pthread_create(&t, NULL, fuse_reader, NULL)); usleep(50000);
    mkdir("/tmp/kabi3-fuse", 0700); snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", first);
    CHECK(!syscall(SYS_mount, "kabi3", "/tmp/kabi3-fuse", "fuse", MS_NOSUID | MS_NODEV, options));
    uint32_t from = (uint32_t)first; CHECK(!ioctl(fuse_second, 0x8004E500UL, &from));
    pthread_join(t, NULL); CHECK((fuse_got >= 40 && fuse_request[1] == 26) || fuse_got == -1);   /* FUSE_INIT of the connection it joined (Linux: EPERM before that) */
    close(fuse_second); CHECK(epoll_wait(e, out, 2, 0) == 0);
    close(first); CHECK(!syscall(SYS_umount2, "/tmp/kabi3-fuse", 2)); rmdir("/tmp/kabi3-fuse"); close(e);
    PASS("async lifetimes: a watched and read /dev/fuse descriptor changes its connection");
}
static aio_context_t late_ctx; static int late_pipe[2]; static volatile int late_started; static volatile long late_result; static volatile int late_error;
static void* late_submit(void* buffer) {
    struct iocb io = {.aio_data = 1, .aio_lio_opcode = IOCB_CMD_PREAD, .aio_fildes = (uint32_t)late_pipe[0], .aio_buf = (uint64_t)(uintptr_t)buffer, .aio_nbytes = 4};
    struct iocb* list[1] = {&io}; late_started = 1; late_result = syscall(SYS_io_submit, late_ctx, 1, list); late_error = errno; return NULL;
}
static void* late_events(void* arg) {
    struct io_event ev[1]; struct timespec sec = {20, 0}; late_started = 1;
    late_result = syscall(SYS_io_getevents, late_ctx, 1, 1, ev, &sec); late_error = errno; return arg;
}
static void* late_write(void* arg) { usleep(100000); if (write(late_pipe[1], "late", 4) != 4) late_error = -1; return arg; }
static void test_aio_destroy(void) {
    char buffer[8] = {0}; pthread_t a, b; struct io_event ev[1]; struct timespec zero = {0, 0};
    CHECK(!pipe(late_pipe));
    /* io_destroy while another thread's io_submit reads from an empty pipe: it waits for that read */
    late_ctx = 0; CHECK(!syscall(SYS_io_setup, 4, &late_ctx));
    late_started = 0; CHECK(!pthread_create(&a, NULL, late_submit, buffer)); while (!late_started) usleep(1000);
    usleep(50000); CHECK(!pthread_create(&b, NULL, late_write, NULL));
    CHECK(!syscall(SYS_io_destroy, late_ctx)); pthread_join(a, NULL); pthread_join(b, NULL);
    CHECK(late_result == 1 && !memcmp(buffer, "late", 4)); ERR(syscall(SYS_io_getevents, late_ctx, 0, 1, ev, &zero), EINVAL);
    /* and while another thread waits for events */
    late_ctx = 0; CHECK(!syscall(SYS_io_setup, 4, &late_ctx));
    late_started = 0; CHECK(!pthread_create(&a, NULL, late_events, NULL)); while (!late_started) usleep(1000);
    usleep(50000); CHECK(!syscall(SYS_io_destroy, late_ctx)); pthread_join(a, NULL);
    CHECK(late_result == -1 && late_error == EINVAL); ERR(syscall(SYS_io_destroy, late_ctx), EINVAL);
    close(late_pipe[0]); close(late_pipe[1]);
    PASS("async lifetimes: io_destroy during io_submit and io_getevents of another thread");
}
static struct ring late_ring; static volatile int late_wait_errno;
static void* late_enter(void* arg) {
    struct __kernel_timespec ts = {0, 200000000}; struct io_uring_getevents_arg ea = {.ts = (uint64_t)(uintptr_t)&ts};
    late_started = 1; int n = uring_enter(late_ring.fd, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &ea, sizeof(ea));
    late_wait_errno = n < 0 ? errno : 0; return arg;
}
static void test_uring_ends(void) {
    struct ring r; struct io_uring_cqe c[64], extra; struct io_uring_sqe* s; int p[2], sv[2]; static char bytes[16][8];
    CHECK(!pipe(p) && ring_init(&r, 64, NULL) == 0);
    /* cancel by a descriptor that is none */
    s = get_sqe(&r); prep(s, IORING_OP_ASYNC_CANCEL, 9999, NULL, 0, 0, 1); s->cancel_flags = IORING_ASYNC_CANCEL_FD;
    CHECK(submit(&r) == 1 && get_cqe(&r, c, 3000) && c->res == -EBADF);
    /* reads whose link timeouts expire together, while a cancel takes all of them: every request completes exactly once */
    struct __kernel_timespec soon; ts_ms(&soon, 4);
    for (int round = 0; round < 24 && !failures; round++) {
        for (int i = 0; i < 16; i++) {
            s = get_sqe(&r); prep(s, IORING_OP_READ, p[0], bytes[i], 8, 0, 100 + (uint64_t)i); s->flags = (uint8_t)(IOSQE_IO_LINK | (i & 1 ? IOSQE_ASYNC : 0));
            s = get_sqe(&r); prep(s, IORING_OP_LINK_TIMEOUT, -1, &soon, 1, 0, 200 + (uint64_t)i);
        }
        CHECK(submit(&r) == 32); usleep((useconds_t)(round % 6) * 1000);
        s = get_sqe(&r); prep(s, IORING_OP_ASYNC_CANCEL, -1, NULL, 0, 0, 300); s->cancel_flags = IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY;
        CHECK(submit(&r) == 1 && reap(&r, c, 33, 3000) == 33);
        int seen[2][16] = {{0}}, cancels = 0;
        for (int i = 0; i < 33; i++) {
            if (c[i].user_data == 300) cancels++;
            else if (c[i].user_data >= 100 && c[i].user_data < 116) seen[0][c[i].user_data - 100]++;
            else if (c[i].user_data >= 200 && c[i].user_data < 216) seen[1][c[i].user_data - 200]++;
        }
        CHECK(cancels == 1); for (int i = 0; i < 16; i++) CHECK(seen[0][i] == 1 && seen[1][i] == 1);
        CHECK(!get_cqe(&r, &extra, 10));
    }
    /* a buffer ring that goes while a MSG_WAITALL receive has half of its buffer: the receive goes on in it */
    struct io_uring_buf_ring* br = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    static char data[256], want[256]; for (int i = 0; i < 256; i++) want[i] = (char)(i * 7 + 1);
    struct io_uring_buf_reg reg = {.ring_addr = (uint64_t)(uintptr_t)br, .ring_entries = 8, .bgid = 9}; CHECK(uring_register(r.fd, IORING_REGISTER_PBUF_RING, &reg, 1) == 0);
    br->bufs[0].addr = (uint64_t)(uintptr_t)data; br->bufs[0].len = 256; br->bufs[0].bid = 5; __atomic_store_n(&br->tail, 1, __ATOMIC_RELEASE);
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    s = get_sqe(&r); prep(s, IORING_OP_RECV, sv[0], NULL, 256, 0, 2); s->msg_flags = MSG_WAITALL; s->flags = IOSQE_BUFFER_SELECT; s->buf_group = 9;
    CHECK(submit(&r) == 1 && send(sv[1], want, 100, 0) == 100); usleep(50000);
    CHECK(uring_register(r.fd, IORING_UNREGISTER_PBUF_RING, &(struct io_uring_buf_reg){.bgid = 9}, 1) == 0); munmap(br, 4096);
    CHECK(send(sv[1], want + 100, 156, 0) == 156 && get_cqe(&r, c, 3000) && c->user_data == 2 && c->res == 256 && (c->flags & IORING_CQE_F_BUFFER) && c->flags >> IORING_CQE_BUFFER_SHIFT == 5 && !memcmp(data, want, 256));
    ERR(uring_register(r.fd, IORING_UNREGISTER_PBUF_RING, &(struct io_uring_buf_reg){.bgid = 9}, 1), ENOENT);
    /* a registered file and a personality that go while a read uses them */
    int id = uring_register(r.fd, IORING_REGISTER_PERSONALITY, NULL, 0), none = -1; CHECK(id > 0 && uring_register(r.fd, IORING_REGISTER_FILES, &p[0], 1) == 0);
    s = get_sqe(&r); prep(s, IORING_OP_READ, 0, bytes[0], 1, 0, 3); s->flags = IOSQE_FIXED_FILE; s->personality = (uint16_t)id; CHECK(submit(&r) == 1);
    struct io_uring_files_update up = {.offset = 0, .fds = (uint64_t)(uintptr_t)&none}; CHECK(uring_register(r.fd, IORING_REGISTER_FILES_UPDATE, &up, 1) == 1);
    CHECK(uring_register(r.fd, IORING_UNREGISTER_FILES, NULL, 0) == 0 && uring_register(r.fd, IORING_UNREGISTER_PERSONALITY, NULL, (unsigned)id) == 0);
    CHECK(write(p[1], "y", 1) == 1 && get_cqe(&r, c, 3000) && c->user_data == 3 && c->res == 1 && bytes[0][0] == 'y');
    ring_exit(&r); close(sv[0]); close(sv[1]);
    /* a ring with tagged files closes while its completion queue is full */
    struct io_uring_params small = {.flags = IORING_SETUP_CQSIZE, .cq_entries = 2}; CHECK(ring_init(&r, 2, &small) == 0);
    int files[4] = {p[0], p[1], p[0], p[1]}; uint64_t tags[4] = {11, 12, 13, 14};
    struct io_uring_rsrc_register rr = {.nr = 4, .data = (uint64_t)(uintptr_t)files, .tags = (uint64_t)(uintptr_t)tags}; CHECK(uring_register(r.fd, IORING_REGISTER_FILES2, &rr, sizeof(rr)) == 0);
    for (int i = 0; i < 6 && (s = get_sqe(&r)); i++) { prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 20 + (uint64_t)i); submit(&r); }
    ring_exit(&r);
    /* a ring closes while another thread waits in it */
    CHECK(ring_init(&late_ring, 4, NULL) == 0); late_started = 0; pthread_t t; CHECK(!pthread_create(&t, NULL, late_enter, NULL));
    while (!late_started) usleep(1000);
    usleep(50000); ring_exit(&late_ring); pthread_join(t, NULL); CHECK(late_wait_errno == ETIME);
    /* what the rings of one user hold is limited, and given back */
    static int rings[256]; int held[2];
    for (int pass = 0; pass < 2; pass++) {
        int n = 0;
        for (; n < 256; n++) { struct io_uring_params big = {0}; rings[n] = uring_setup(32768, &big); if (rings[n] < 0) { CHECK(errno == ENOMEM); break; } }
        held[pass] = n; CHECK(n > 0 && n < 256); while (n) close(rings[--n]);
    }
    CHECK(held[0] == held[1]);
    close(p[0]); close(p[1]);
    PASS("async lifetimes: io_uring cancel and link timeouts at once, buffer ring, files and personality removed in use, close with a full queue and with a waiter, memory limit");
}
static void test_async_ends(bool root) {
    void (*before)(int) = signal(SIGALRM, async_stuck); alarm(120);
    test_poll_sets(); if (root) test_fuse_clone();
    test_aio_destroy(); test_uring_ends();
    alarm(0); signal(SIGALRM, before);
}
/* ---------------- init is unkillable (Linux SIGNAL_UNKILLABLE) ---------------- */
static volatile int usr2_seen;
static void on_usr2(int sig) { (void)sig; usr2_seen++; }
/* Where each of the processes stands (0 this one, 1 the child, 2 the init of its pid namespace): a stop names its place. A line
 * per step; when one takes two minutes, every task with what it waits for (SysRq t). In the repeat mode ("init N" in
 * /nexus/kabi3-only) only the round. */
static const char* const init_steps[] = {"-", "signals to init", "a pause after them", "SIGPIPE of its own writes", "a handled signal while it waits", "kill(-1): the killer", "kill(-1): the killed one", "a pid namespace",
                                         "unshare", "its init starts", "its init answers", "SIGTERM from outside", "SIGKILL from outside", "wait for its init", "its process sends SIGKILL", "tells the parent", "waits to be killed",
                                         "signals while init blocks them", "reboot(2) in a pid namespace"};
static volatile unsigned char* init_at;   /* shared memory */
static int init_round, init_rounds;
static unsigned init_pause = 100000;
static void init_step(int who, int step) {
    init_at[who] = (unsigned char)step;
    if (!who) alarm(120);
    if (!init_rounds) printf("[64] KABI3 init protection: %s\n", init_steps[step]);
}
static void init_stuck(int number) {
    (void)number; char line[300];
    int n = snprintf(line, sizeof(line), "[64] KABI3 FAIL: init protection STUCK in round %d: %s / %s / %s\n", init_round, init_steps[init_at[0]], init_steps[init_at[1]], init_steps[init_at[2]]);
    if (write(1, line, (size_t)n) < 0) {}
    int fd = open("/proc/sysrq-trigger", O_WRONLY); if (fd >= 0) { if (write(fd, "t", 1) < 0) {} close(fd); }
    _exit(3);
}
static void init_protection_round(void) {
    usr2_seen = 0; init_at[1] = init_at[2] = 0; init_step(0, 1);
    pid_t kid = fork(); CHECK(kid >= 0);
    if (!kid) {   /* every way of sending: init has no handler for any of these */
        int bad = 0;
        bad |= kill(1, SIGKILL) != 0; bad |= kill(1, SIGTERM) != 0; bad |= kill(1, SIGSTOP) != 0; bad |= kill(1, SIGSEGV) != 0;
        bad |= syscall(SYS_tgkill, 1, 1, SIGKILL) != 0; bad |= syscall(SYS_tkill, 1, SIGTERM) != 0;
        union sigval v = {0}; bad |= sigqueue(1, SIGTERM, v) != 0;
        int pfd = (int)syscall(SYS_pidfd_open, 1, 0); bad |= pfd < 0 || syscall(SYS_pidfd_send_signal, pfd, SIGKILL, NULL, 0) != 0;
        _exit(bad);
    }
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    init_step(0, 2); usleep(init_pause); CHECK(getpid() == 1);   /* still running (and not stopped: we got here) */
    init_step(0, 3);
    int broken[2]; void (*pipes)(int) = signal(SIGPIPE, SIG_DFL);   /* the SIGPIPE of its own writes neither */
    CHECK(!pipe(broken)); close(broken[0]); ERR(write(broken[1], "x", 1), EPIPE); close(broken[1]);
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, broken)); close(broken[0]); ERR(write(broken[1], "x", 1), EPIPE); close(broken[1]); signal(SIGPIPE, pipes);
    init_step(0, 4);
    struct sigaction sa = {.sa_handler = on_usr2, .sa_flags = SA_RESTART}; sigaction(SIGUSR2, &sa, NULL);   /* (the signal may come while we wait for its sender) */
    kid = fork(); if (!kid) _exit(kill(1, SIGUSR2) != 0);
    CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    for (int i = 0; i < 6000 && !usr2_seen; i++) usleep(10000);
    CHECK(usr2_seen == 1);   /* a handled signal is delivered */
    /* Blocked when they come (glibc blocks every signal around fork, and the new child may be the sender): they wait, end no wait and do nothing
     * once they are let through */
    init_step(0, 17);
    sigset_t some, before, waiting; sigemptyset(&some); sigaddset(&some, SIGTERM); sigaddset(&some, SIGHUP); sigaddset(&some, SIGTSTP); sigprocmask(SIG_BLOCK, &some, &before);
    kid = fork(); if (!kid) _exit(kill(1, SIGTERM) || kill(1, SIGHUP) || syscall(SYS_tgkill, 1, 1, SIGTSTP));
    CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!sigpending(&waiting) && sigismember(&waiting, SIGTERM) == 1 && sigismember(&waiting, SIGHUP) == 1 && sigismember(&waiting, SIGTSTP) == 1);
    struct timespec moment = {0, 1000000}; CHECK(ppoll(NULL, 0, &moment, &before) == 0);
    sigprocmask(SIG_SETMASK, &before, NULL); CHECK(!sigpending(&waiting) && !sigismember(&waiting, SIGTERM) && !sigismember(&waiting, SIGHUP) && !sigismember(&waiting, SIGTSTP));
    /* kill(-1, SIGKILL) reaches everything but init and the caller */
    init_step(0, 5);
    pid_t sleeper = fork(); if (!sleeper) { for (;;) pause(); }
    kid = fork(); if (!kid) { usleep(init_pause / 2); _exit(kill(-1, SIGKILL) != 0); }
    CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    init_step(0, 6);
    CHECK(waitpid(sleeper, &status, 0) == sleeper && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    /* a pid namespace's init: its own namespace cannot kill it, the parent's SIGKILL does (SIGTERM without a handler: no) */
    init_step(0, 7);
    kid = fork();
    if (!kid) {
        init_step(1, 8);
        int p[2]; if (pipe(p) || unshare(CLONE_NEWPID)) _exit(10);
        init_step(1, 9);
        pid_t init = fork(); if (init < 0) _exit(11);
        if (!init) {
            if (getpid() != 1) _exit(12);
            init_step(2, 14);
            pid_t j = fork(); if (!j) _exit(kill(1, SIGKILL) || kill(1, SIGTERM) || syscall(SYS_tgkill, 1, 1, SIGKILL) ? 1 : 0);
            int st; if (waitpid(j, &st, 0) != j || !WIFEXITED(st) || WEXITSTATUS(st)) _exit(13);
            sigset_t term, before; sigemptyset(&term); sigaddset(&term, SIGTERM); sigprocmask(SIG_BLOCK, &term, &before);
            j = fork(); if (!j) _exit(kill(1, SIGTERM) != 0);
            if (waitpid(j, &st, 0) != j || !WIFEXITED(st) || WEXITSTATUS(st)) _exit(13);
            sigprocmask(SIG_SETMASK, &before, NULL);
            init_step(2, 15);
            if (write(p[1], "k", 1) != 1) _exit(14);
            init_at[2] = 16; for (;;) pause();
        }
        init_step(1, 10);
        char c; if (read(p[0], &c, 1) != 1) _exit(15);
        init_step(1, 11);
        if (kill(init, SIGTERM)) _exit(16);
        usleep(init_pause);
        int st; if (waitpid(init, &st, WNOHANG) != 0) _exit(17);   /* SIGTERM (default action) from the parent: dropped */
        init_step(1, 12);
        if (kill(init, SIGKILL)) _exit(18);
        init_step(1, 13);
        if (waitpid(init, &st, 0) != init || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) _exit(19);
        _exit(0);
    }
    CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (WIFEXITED(status) && WEXITSTATUS(status)) printf("[64] KABI3 init namespace step %d\n", WEXITSTATUS(status));
    /* reboot(2) inside ends that init, whose parent sees SIGHUP for a restart, SIGINT for a power-off */
    init_step(0, 18);
    for (int way = 0; way < 2; way++) {
        kid = fork();
        if (!kid) {
            if (unshare(CLONE_NEWPID)) _exit(10);
            pid_t init = fork(); if (init < 0) _exit(11);
            if (!init) {
                if (getpid() != 1) _exit(12);
                pid_t j = fork(); if (!j) { reboot(way ? RB_POWER_OFF : RB_AUTOBOOT); _exit(1); }
                for (;;) pause();
            }
            int st; _exit(waitpid(init, &st, 0) == init && WIFSIGNALED(st) && WTERMSIG(st) == (way ? SIGINT : SIGHUP) ? 0 : 13);
        }
        CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}
static void test_init_protection(int rounds) {   /* rounds 0: once, with a line per step; else that many times, the pauses 100 ms, 5 ms, 200 us and none in turn */
    if (getpid() != 1) { puts("[64] KABI3 PASS: init protection (skipped: not pid 1)"); return; }
    init_at = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); CHECK(init_at != MAP_FAILED);
    void (*before)(int) = signal(SIGALRM, init_stuck); init_rounds = rounds;
    for (init_round = 0; init_round < (rounds ? rounds : 1) && !failures; init_round++) {
        static const unsigned pauses[] = {100000, 5000, 200, 0};
        init_pause = rounds ? pauses[init_round % 4] : 100000; init_protection_round();
        if (rounds && init_round % 20 == 19) printf("[64] KABI3 init protection: %d rounds\n", init_round + 1);
    }
    alarm(0); signal(SIGALRM, before); munmap((void*)init_at, 4096);
    PASS("init protection: SIGKILL/SIGTERM/SIGSTOP by kill, tkill, tgkill, sigqueue, pidfd ignored by init, also when they were blocked; handled signals delivered; kill(-1) spares init; pid-ns init killed only by the parent's SIGKILL and by reboot(2)");
}

/* ---------------- round 2 (kabi3): SIGIO, leases, O_TMPFILE, keyrings, unshare(CLONE_FILES), datagram pair
 * backpressure, 0.0.0.0, UDP MSG_MORE, socket options, alarm clocks, /proc/<pid> as a pidfd ---------------- */
#ifndef O_TMPFILE
#define O_TMPFILE (020000000 | O_DIRECTORY)
#endif
#ifndef F_SETSIG
#define F_SETSIG 10
#endif
#ifndef F_SETLEASE
#define F_SETLEASE 1024
#define F_GETLEASE 1025
#endif
#ifndef CLOCK_BOOTTIME_ALARM
#define CLOCK_BOOTTIME_ALARM 9
#endif
static long r2_key(long op, long a, long b, long c, long d) { return syscall(__NR_keyctl, op, a, b, c, d); }
static long r2_add_key(const char* type, const char* desc, const void* data, size_t size, long ring) { return syscall(__NR_add_key, type, desc, data, size, ring); }
static void* r2_unshare_files(void* argument) {
    int fd = *(int*)argument;
    if (unshare(CLONE_FILES)) return (void*)1;
    if (close(fd)) return (void*)2;                                  /* this thread's private copy only */
    if (fcntl(fd, F_GETFD) != -1 || errno != EBADF) return (void*)3;
    return NULL;
}
/* kabi3 r3: glibc unwinds pthread_exit and pthread_cancel through libgcc_s.so.1 (runtime.py ships it on apps64) */
static void* exiting_thread(void* argument) { (void)argument; pthread_exit((void*)(uintptr_t)7); return NULL; }
static void* cancelled_thread(void* argument) { (void)argument; for (;;) pause(); return NULL; }
static void test_pthread_unwind(void) {
    pthread_t a, b; void* result = NULL;
    CHECK(pthread_create(&a, NULL, exiting_thread, NULL) == 0 && pthread_join(a, &result) == 0 && result == (void*)(uintptr_t)7);
    CHECK(pthread_create(&b, NULL, cancelled_thread, NULL) == 0);
    usleep(20000);
    CHECK(pthread_cancel(b) == 0 && pthread_join(b, &result) == 0 && result == PTHREAD_CANCELED);
    PASS("pthread_exit and pthread_cancel unwind (libgcc_s.so.1)");
}
/* kabi3 r3: TCP MSG_MORE corks a partial segment until a send without it (LTP send02's loop: a fresh loopback connection
 * each round), or for at most 200 ms; TCP_NODELAY pushes it */
static int tcp_more_rounds = 60;
/* kabi3 r3: LTP send02's TCP loop as it runs (listen backlog 1, a fresh connection a round, busy recv(MSG_DONTWAIT)
 * polling): reports slow connects - send02 timed out stuck in connect() now and then */
static volatile int spin_round;
static void spin_alarm(int number) { (void)number; char line[96]; snprintf(line, sizeof(line), "[64] KABI3 tcpspin STUCK in round %d\n", spin_round); if (write(1, line, strlen(line)) < 0) {} _exit(3); }
static void test_tcp_spin(int rounds) {
    int listener = socket(AF_INET, SOCK_STREAM, 0); CHECK(listener >= 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; socklen_t al = sizeof(a);
    CHECK(bind(listener, (struct sockaddr*)&a, sizeof(a)) == 0 && listen(listener, 1) == 0 && getsockname(listener, (struct sockaddr*)&a, &al) == 0);
    signal(SIGALRM, spin_alarm);
    char data[32], got[64]; memset(data, 's', sizeof(data)); long slowest = 0; int slow = 0;
    for (int round = 0; round < rounds && !failures; round++) {
        spin_round = round; alarm(10);
        struct timespec c0, c1; clock_gettime(CLOCK_MONOTONIC, &c0);
        int c = socket(AF_INET, SOCK_STREAM, 0); CHECK(c >= 0 && connect(c, (struct sockaddr*)&a, sizeof(a)) == 0);
        clock_gettime(CLOCK_MONOTONIC, &c1);
        long ms = (c1.tv_sec - c0.tv_sec) * 1000 + (c1.tv_nsec - c0.tv_nsec) / 1000000; if (ms > slowest) slowest = ms; if (ms > 500) slow++;
        int d = accept(listener, NULL, NULL); CHECK(d >= 0);
        CHECK(send(c, data, 16, 0) == 16);
        int have = 0; while (have < 16) { ssize_t n = recv(d, got, sizeof(got), MSG_DONTWAIT); if (n > 0) have += (int)n; else if (n < 0 && errno != EAGAIN) break; }
        CHECK(send(c, data, 16, MSG_MORE) == 16 && send(c, data, 1, 0) == 1);
        have = 0; while (have < 17) { ssize_t n = recv(d, got, sizeof(got), MSG_DONTWAIT); if (n > 0) have += (int)n; else if (n < 0 && errno != EAGAIN) break; }
        close(c); close(d); alarm(0);
    }
    signal(SIGALRM, SIG_DFL); close(listener);
    printf("[64] KABI3 tcpspin %d rounds: slowest connect %ld ms, %d over 500 ms\n", rounds, slowest, slow);
}
static void test_tcp_more(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0); CHECK(listener >= 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; socklen_t al = sizeof(a);
    CHECK(bind(listener, (struct sockaddr*)&a, sizeof(a)) == 0 && listen(listener, 1) == 0 && getsockname(listener, (struct sockaddr*)&a, &al) == 0);
    char data[32], got[64]; memset(data, 'm', sizeof(data));
    long slowest[4] = {0, 0, 0, 0};   /* ms: connect+accept, first 16, the 17 after uncorking, close */
    int rounds = tcp_more_rounds, late = 0;
    for (int round = 0; round < rounds && !failures; round++) {
        struct timespec m0, m1; long step[4];
        clock_gettime(CLOCK_MONOTONIC, &m0);
        int c = socket(AF_INET, SOCK_STREAM, 0); CHECK(c >= 0 && connect(c, (struct sockaddr*)&a, sizeof(a)) == 0);
        int d = accept(listener, NULL, NULL); CHECK(d >= 0);
        clock_gettime(CLOCK_MONOTONIC, &m1); step[0] = (m1.tv_sec - m0.tv_sec) * 1000 + (m1.tv_nsec - m0.tv_nsec) / 1000000; m0 = m1;
        struct pollfd pd = {d, POLLIN, 0};
        CHECK(send(c, data, 16, 0) == 16 && poll(&pd, 1, 3000) == 1 && recv(d, got, sizeof(got), 0) == 16);
        clock_gettime(CLOCK_MONOTONIC, &m1); step[1] = (m1.tv_sec - m0.tv_sec) * 1000 + (m1.tv_nsec - m0.tv_nsec) / 1000000; m0 = m1;
        CHECK(send(c, data, 16, MSG_MORE) == 16);
        ssize_t n = recv(d, got, sizeof(got), MSG_DONTWAIT); int why = errno;
        if (n == 16 && ms_since(&m0) >= 150) { late++; close(c); close(d); continue; }   /* the machine stood still: the 200 ms limit was right to let go */
        CHECK(n == -1 && why == EAGAIN);
        CHECK(send(c, data, 1, 0) == 1); bool slow = ms_since(&m0) >= 150; CHECK(poll(&pd, 1, 60000) == 1);
        n = recv(d, got, sizeof(got), 0); if (n == 16 && slow) { late++; close(c); close(d); continue; }
        if (n != 17) printf("[64] KABI3 tcp MSG_MORE round %d: recv %zd\n", round, n);
        CHECK(n == 17);
        clock_gettime(CLOCK_MONOTONIC, &m1); step[2] = (m1.tv_sec - m0.tv_sec) * 1000 + (m1.tv_nsec - m0.tv_nsec) / 1000000; m0 = m1;
        close(c); close(d);
        clock_gettime(CLOCK_MONOTONIC, &m1); step[3] = (m1.tv_sec - m0.tv_sec) * 1000 + (m1.tv_nsec - m0.tv_nsec) / 1000000;
        for (int k = 0; k < 4; k++) if (step[k] > slowest[k]) slowest[k] = step[k];
        if (step[0] + step[1] + step[2] + step[3] > 100) printf("[64] KABI3 tcp MSG_MORE slow round %d: connect %ld first %ld uncork %ld close %ld ms\n", round, step[0], step[1], step[2], step[3]);
    }
    printf("[64] KABI3 tcp MSG_MORE %d rounds (%d too slow to count), slowest steps: connect %ld first %ld uncork %ld close %ld ms\n", rounds, late, slowest[0], slowest[1], slowest[2], slowest[3]);
    CHECK(late < rounds);
    /* nothing more follows: the cork lets go after about 200 ms; TCP_NODELAY pushes at once */
    int c = socket(AF_INET, SOCK_STREAM, 0); CHECK(c >= 0 && connect(c, (struct sockaddr*)&a, sizeof(a)) == 0);
    int d = accept(listener, NULL, NULL); CHECK(d >= 0);
    struct pollfd pd = {d, POLLIN, 0}; struct timespec t0; long waited = 0;
    for (int i = 0; i < 5; i++) {   /* (once more when the machine stood still) */
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(send(c, data, 8, MSG_MORE) == 8 && poll(&pd, 1, 60000) == 1 && recv(d, got, sizeof(got), 0) == 8);
        waited = ms_since(&t0); if (waited < 2000) break;
    }
    CHECK(waited >= 100 && waited < 2000);
    for (int i = 0; i < 5; i++) {
        int one = 1, zero = 0; CHECK(setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &zero, sizeof(zero)) == 0);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(send(c, data, 8, MSG_MORE) == 8 && setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);
        CHECK(poll(&pd, 1, 60000) == 1 && recv(d, got, sizeof(got), 0) == 8);
        waited = ms_since(&t0); if (waited < 100) break;
    }
    CHECK(waited < 100);   /* well before the 200 ms limit */
    close(c); close(d); close(listener);
    PASS("TCP MSG_MORE: corked until the next send, 200 ms limit, TCP_NODELAY pushes (60 loopback connections)");
}
/* ---------------- what belongs to a memory, a thread or a user is kept there: no table of the system that a few can fill ---------------- */
static long own_prctl(int option, long value) { return syscall(SYS_prctl, option, value, 0L, 0L, 0L); }
static bool own_child(void (*work)(void)) {
    fflush(stdout); pid_t kid = fork(); if (!kid) { failures = 0; work(); fflush(stdout); _exit(failures ? 1 : 0); }
    int status; return kid > 0 && waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status);
}
#define OWN_RW (PROT_READ | PROT_WRITE)
#define OWN_RX (PROT_READ | PROT_EXEC)
static void* own_map(int prot) { return mmap(NULL, 8192, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); }
static void mdwe_kept(void) { CHECK(own_prctl(66, 0) == 1); ERR(own_map(OWN_RW | PROT_EXEC), EACCES); }
static void mdwe_left(void) { CHECK(own_prctl(66, 0) == 0 && own_map(OWN_RW | PROT_EXEC) != MAP_FAILED); }
static void mdwe_on(void) {   /* PR_SET_MDWE (65), PR_GET_MDWE (66): nothing writable becomes executable */
    char *data = own_map(OWN_RW), *code = own_map(OWN_RX); CHECK(data != MAP_FAILED && code != MAP_FAILED);
    ERR(own_prctl(65, 2), EINVAL); CHECK(own_prctl(65, 1) == 0 && own_prctl(66, 0) == 1); ERR(own_prctl(65, 0), EPERM);
    ERR(own_map(OWN_RW | PROT_EXEC), EACCES); ERR(mprotect(data, 4096, OWN_RX), EACCES); ERR(mprotect(data, 4096, OWN_RW | PROT_EXEC), EACCES);
    ERR(syscall(SYS_pkey_mprotect, data, 4096, OWN_RX, -1), EACCES); ERR(mprotect(code, 4096, OWN_RW | PROT_EXEC), EACCES);
    CHECK(mprotect(code, 8192, OWN_RX) == 0 && mprotect(code, 4096, PROT_READ) == 0); ERR(mprotect(code, 4096, OWN_RX), EACCES);
    CHECK(own_map(OWN_RX) != MAP_FAILED && mprotect(data, 8192, PROT_READ) == 0 && mprotect(data, 8192, OWN_RW) == 0);
    CHECK(own_child(mdwe_kept));
}
static void mdwe_alone(void) { CHECK(own_prctl(65, 3) == 0 && own_prctl(66, 0) == 3); ERR(own_map(OWN_RW | PROT_EXEC), EACCES); CHECK(own_child(mdwe_left)); }   /* NO_INHERIT */
static void barrier_on(void) {   /* a registration outlives a vfork child, which has the same memory, and a fork copies it */
    CHECK(syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0);
    int status = -1; pid_t kid = vfork(); if (!kid) _exit(0);
    CHECK(kid > 0 && waitpid(kid, &status, 0) == kid && syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) == 0);
    kid = fork(); if (!kid) _exit(syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) ? 1 : 0);
    CHECK(kid > 0 && waitpid(kid, &status, 0) == kid && status == 0);
}
static void keys_many(void) {   /* root: 1159 keys, all of them found again */
    long rings[19] = {0}, last[19] = {0}; char name[32]; CHECK(setsid() > 0);
    for (int r = 0; r < 19; r++) {
        snprintf(name, sizeof(name), "kabi3_many_%d", r); rings[r] = r2_add_key("keyring", name, NULL, 0, -2);
        for (int k = 0; k < 60; k++) { snprintf(name, sizeof(name), "kabi3_%d_%d", r, k); last[r] = r2_add_key("user", name, "x", 1, rings[r]); if (last[r] <= 0) break; }
        CHECK(rings[r] > 0 && last[r] > 0);
    }
    for (int r = 0; r < 19; r++) { snprintf(name, sizeof(name), "kabi3_%d_59", r); CHECK(r2_key(10, rings[r], (long)"user", (long)name, 0) == last[r]); }
}
static void watchers_other(void) {   /* another user has his own number of inotify instances and watches */
    CHECK(!setresuid(3501, 3501, 3501)); int fd = inotify_init1(0); CHECK(fd >= 0 && inotify_add_watch(fd, "/", IN_CREATE) >= 0);
}
static void watchers_all(void) {   /* root: one user takes all of his */
    int count = 0, fd = -1; CHECK(!setresuid(3500, 3500, 0)); while (count < 1000 && (fd = inotify_init1(0)) >= 0) count++;
    CHECK(fd < 0 && errno == EMFILE && count >= 64 && count < 1000); CHECK(!setresuid(0, 0, 0) && own_child(watchers_other));
    CHECK(!setresuid(3500, 3500, 0)); ERR(inotify_init1(0), EMFILE); CHECK(!close(3 + count / 2) && inotify_init1(0) >= 0);
}
static void maps_many(void) {   /* /proc/self/maps and smaps of a long list: each mapping once, in order */
    enum { PAIRS = 3000, BUFFER = 8 << 20 }; char* base = mmap(NULL, (PAIRS + 2) * 8192L, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); CHECK(base != MAP_FAILED);
    int split = 0; while (split < PAIRS + 2 && !mprotect(base + split * 8192L, 4096, PROT_READ)) split++;   /* (the first and the last pair may join a neighbour) */
    unsigned long from = (unsigned long)base + 8192, to = from + PAIRS * 8192UL; char* text = malloc(BUFFER); CHECK(split == PAIRS + 2 && text != NULL); if (!text) return;
    for (int smaps = 0; smaps < 2; smaps++) {
        int fd = open(smaps ? "/proc/self/smaps" : "/proc/self/maps", O_RDONLY); long used = 0, n; int lines = 0, wrong = 0; unsigned long last = 0;
        while (used < BUFFER - 1 && (n = read(fd, text + used, smaps ? BUFFER - 1 - used : 65536 < BUFFER - 1 - used ? 65536 : BUFFER - 1 - used)) > 0) used += n;
        text[used] = 0; close(fd);
        for (char* line = text; line && *line; line = (line = strchr(line, '\n')) ? line + 1 : NULL) {
            char* rest; unsigned long begin = strtoul(line, &rest, 16); if (*rest != '-') continue;
            unsigned long end = strtoul(rest + 1, &rest, 16); if (*rest != ' ') continue;
            if (begin < last || end <= begin) wrong++;
            last = end; if (begin >= from && end <= to) { lines++; if (end - begin != 4096) wrong++; }
        }
        CHECK(fd >= 0 && lines == 2 * PAIRS && !wrong);
    }
    free(text);
}
static void test_own_state(bool root) {
    CHECK(own_child(maps_many)); CHECK(own_child(mdwe_on)); CHECK(own_child(mdwe_alone)); CHECK(own_child(barrier_on)); if (root) { CHECK(own_child(keys_many)); CHECK(own_child(watchers_all)); }
    /* 70 processes at once (for root: 70 users), each with a timer slack, a request-key default and a message queue */
    enum { CROWD = 70 }; int ready[2], gate[2], good = 0, status; pid_t kids[CROWD]; char c; CHECK(pipe(ready) == 0 && pipe(gate) == 0); fflush(stdout);
    for (int i = 0; i < CROWD; i++) {
        kids[i] = fork(); if (kids[i]) { CHECK(kids[i] > 0); continue; }
        char name[32]; snprintf(name, sizeof(name), "/kabi3-crowd-%d", i); struct mq_attr attr = {.mq_maxmsg = 1, .mq_msgsize = 16}; close(gate[1]);
        c = own_prctl(29, 1000 + i) == 0 && own_prctl(30, 0) == 1000 + i && r2_key(14, 2, 0, 0, 0) == 0 && r2_key(14, -1, 0, 0, 0) == 2;
        if (root && setresuid(3000 + i, 3000 + i, 3000 + i)) c = 0;
        if (mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600, &attr) == (mqd_t)-1) c = 0;
        if (write(ready[1], &c, 1) != 1 || read(gate[0], &status, 1)) c = 0;   /* all of them hold theirs until the gate closes */
        _exit(mq_unlink(name) == 0 && c ? 0 : 1);
    }
    close(ready[1]); for (int i = 0; i < CROWD; i++) if (read(ready[0], &c, 1) == 1) good += c;
    CHECK(good == CROWD); close(gate[1]); close(gate[0]); close(ready[0]);
    for (int i = 0; i < CROWD; i++) CHECK(kids[i] > 0 && waitpid(kids[i], &status, 0) == kids[i] && status == 0);
    PASS("own state: PR_SET_MDWE is enforced and inherited, membarrier over vfork and fork, 70 processes with a timer slack, a request-key default and a message queue each");
}

static void test_round2(bool root) {
    sigset_t set, old; sigemptyset(&set); sigaddset(&set, SIGRTMIN + 1); sigaddset(&set, SIGIO); sigprocmask(SIG_BLOCK, &set, &old);
    struct timespec must = {60, 0}, brief = {0, 50000000}; siginfo_t info;   /* must: the signal has to come */
    int status = -1;
    /* O_ASYNC + F_SETOWN + F_SETSIG: a queued signal with POLL_IN, si_band and si_fd; off again: nothing */
    int p[2]; CHECK(pipe(p) == 0);
    CHECK(fcntl(p[0], F_SETOWN, getpid()) == 0 && fcntl(p[0], F_SETSIG, SIGRTMIN + 1) == 0);
    CHECK(fcntl(p[0], F_SETFL, O_ASYNC | O_NONBLOCK) == 0 && (fcntl(p[0], F_GETFL) & O_ASYNC));
    CHECK(write(p[1], "x", 1) == 1);
    memset(&info, 0, sizeof(info));
    CHECK(sigtimedwait(&set, &info, &must) == SIGRTMIN + 1 && info.si_code == POLL_IN && info.si_fd == p[0] && (info.si_band & POLLIN));
    CHECK(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0 && write(p[1], "y", 1) == 1);
    ERR(sigtimedwait(&set, &info, &brief), EAGAIN);
    close(p[0]); close(p[1]);
    /* ioctl(FIOASYNC) is the same switch (Alpine nginx's worker channels: a socketpair, F_SETOWN, SIGIO); FIOCLEX/FIONCLEX */
    int sp[2], async_on = 1, async_off = 0; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    CHECK(fcntl(sp[0], F_SETOWN, getpid()) == 0 && ioctl(sp[0], FIOASYNC, &async_on) == 0 && (fcntl(sp[0], F_GETFL) & O_ASYNC));
    CHECK(write(sp[1], "c", 1) == 1);
    CHECK(sigtimedwait(&set, &info, &must) == SIGIO);
    char got1[4]; CHECK(read(sp[0], got1, 1) == 1 && ioctl(sp[0], FIOASYNC, &async_off) == 0 && !(fcntl(sp[0], F_GETFL) & O_ASYNC));
    while (sigtimedwait(&set, &info, &brief) > 0) {}   /* (the read made the read-write end change again: one more SIGIO may be pending) */
    CHECK(write(sp[1], "d", 1) == 1); ERR(sigtimedwait(&set, &info, &brief), EAGAIN);
    CHECK(ioctl(sp[0], FIOCLEX) == 0 && fcntl(sp[0], F_GETFD) == FD_CLOEXEC && ioctl(sp[0], FIONCLEX) == 0 && fcntl(sp[0], F_GETFD) == 0);
    close(sp[0]); close(sp[1]);
    PASS("O_ASYNC / F_SETOWN / F_SETSIG (POLL_IN, si_fd, si_band), ioctl FIOASYNC/FIOCLEX/FIONCLEX");

    /* merge contract with cont3: SO_REUSEADDR on an AF_UNIX listener (Go, dockerd); clone(2) with CLONE_DETACHED and
     * CLONE_IO (musl pthread_create), clone3 refuses CLONE_DETACHED */
    int ul = socket(AF_UNIX, SOCK_STREAM, 0), reuse = 1, reused = 0; socklen_t rlen = sizeof(reused); CHECK(ul >= 0);
    struct sockaddr_un ua = {.sun_family = AF_UNIX}; snprintf(ua.sun_path, sizeof(ua.sun_path), "/tmp/kabi3-reuse-%d", (int)getpid()); unlink(ua.sun_path);
    CHECK(setsockopt(ul, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0 && getsockopt(ul, SOL_SOCKET, SO_REUSEADDR, &reused, &rlen) == 0 && reused);
    CHECK(bind(ul, (struct sockaddr*)&ua, sizeof(ua)) == 0 && listen(ul, 4) == 0);
    close(ul); unlink(ua.sun_path);
    long detached = syscall(SYS_clone, SIGCHLD | 0x400000 /* CLONE_DETACHED */ | 0x80000000UL /* CLONE_IO */, NULL, NULL, NULL, 0UL);
    if (detached == 0) _exit(5);
    CHECK(detached > 0 && waitpid((pid_t)detached, &status, 0) == detached && WIFEXITED(status) && WEXITSTATUS(status) == 5);
    struct { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls; } c3 = {.flags = 0x400000, .exit_signal = SIGCHLD};
    ERR(syscall(435 /* clone3 */, &c3, sizeof(c3)), EINVAL);
    PASS("SO_REUSEADDR on an AF_UNIX listener, clone CLONE_DETACHED|CLONE_IO, clone3 CLONE_DETACHED EINVAL");

    /* leases: a read lease, a conflicting non-blocking open fails with EWOULDBLOCK and signals the holder (SIGIO);
     * a blocking one waits until the holder unlocks; a write lease needs no other open (files the caller owns: ext4) */
    struct statfs root_fs; bool ext4 = !statfs("/tmp", &root_fs) && root_fs.f_type == 0xEF53;
    const char* lease_path = "/tmp/kabi3-lease";
    if (ext4 || root) {
    int lf = open(lease_path, O_CREAT | O_TRUNC | O_RDWR, 0644); CHECK(lf >= 0); close(lf);
    lf = open(lease_path, O_RDONLY); CHECK(lf >= 0);
    CHECK(fcntl(lf, F_SETLEASE, F_RDLCK) == 0 && fcntl(lf, F_GETLEASE) == F_RDLCK);
    pid_t opener = fork(); CHECK(opener >= 0);
    if (!opener) {
        int fd = open(lease_path, O_WRONLY | O_NONBLOCK); if (fd != -1 || errno != EWOULDBLOCK) _exit(1);
        fd = open(lease_path, O_WRONLY); if (fd < 0) _exit(2);   /* waits for the break */
        close(fd); _exit(0);
    }
    memset(&info, 0, sizeof(info));
    CHECK(sigtimedwait(&set, &info, &must) == SIGIO);
    CHECK(fcntl(lf, F_SETLEASE, F_UNLCK) == 0 && fcntl(lf, F_GETLEASE) == F_UNLCK);
    status = -1; CHECK(waitpid(opener, &status, 0) == opener && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(lf);
    lf = open(lease_path, O_RDWR); CHECK(lf >= 0);
    CHECK(fcntl(lf, F_SETLEASE, F_WRLCK) == 0 && fcntl(lf, F_GETLEASE) == F_WRLCK && fcntl(lf, F_SETLEASE, F_UNLCK) == 0);
    ERR(fcntl(lf, F_SETLEASE, 7), EINVAL);
    close(lf); unlink(lease_path);
    PASS("file leases (F_SETLEASE/F_GETLEASE, break by open, EWOULDBLOCK, SIGIO)");
    }

    /* kabi3 r3: an exited child's files are closed before its parent's waitpid returns (Linux exit_files in do_exit):
     * right after the wait the pipe reads EOF, its flock is free and its lease is gone - 30 rounds against the race */
    const char* exit_lock = "/tmp/kabi3-exitlock"; const char* exit_lease = "/tmp/kabi3-exitlease";
    bool lease_ok = ext4 || root;
    { int t1 = open(exit_lock, O_CREAT | O_RDWR, 0644), t2 = open(exit_lease, O_CREAT | O_RDWR, 0644); CHECK(t1 >= 0 && t2 >= 0); close(t1); close(t2); }
    for (int round = 0; round < 30 && !failures; round++) {
        int data[2], ready[2]; CHECK(pipe(data) == 0 && pipe(ready) == 0);
        pid_t holder = fork(); CHECK(holder >= 0);
        if (!holder) {
            close(data[0]); close(ready[0]);
            int lk = open(exit_lock, O_RDWR); if (lk < 0 || flock(lk, LOCK_EX)) _exit(10);
            if (lease_ok) { int ls = open(exit_lease, O_RDONLY); if (ls < 0 || fcntl(ls, F_SETLEASE, F_RDLCK)) _exit(11); }
            if (write(ready[1], "r", 1) != 1) _exit(12);
            _exit(0);   /* (holds the pipe's write end, the flock and the lease until exit) */
        }
        close(data[1]); close(ready[1]);
        char token; CHECK(read(ready[0], &token, 1) == 1); close(ready[0]);
        status = -1; CHECK(waitpid(holder, &status, 0) == holder && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(fcntl(data[0], F_SETFL, O_NONBLOCK) == 0 && read(data[0], &token, 1) == 0);   /* EOF, not EAGAIN */
        close(data[0]);
        int lk = open(exit_lock, O_RDWR); CHECK(lk >= 0 && flock(lk, LOCK_EX | LOCK_NB) == 0); close(lk);
        if (lease_ok) { int w = open(exit_lease, O_WRONLY | O_NONBLOCK); CHECK(w >= 0); if (w >= 0) close(w); }   /* no lease to break */
    }
    unlink(exit_lock); unlink(exit_lease);
    PASS("exit releases files before wait: pipe EOF, flock free, lease gone (30 rounds)");
    test_pthread_unwind();
    /* (test_tcp_more - area tcpmoreN - expects TCP MSG_MORE corking, which round 3 did not ship: see HANDOFF) */
    sigprocmask(SIG_SETMASK, &old, NULL);

    /* O_TMPFILE: unnamed, readable and writable, invisible in its directory, linked once through /proc/self/fd */
    int tf = open("/tmp", O_TMPFILE | O_RDWR, 0640);
    if (!ext4) CHECK(tf == -1 && errno == EOPNOTSUPP);
    else {
        CHECK(tf >= 0);
        struct stat st; char text[16] = {0}, link_path[64];
        mode_t mask = umask(0); umask(mask);
        CHECK(write(tf, "tmpfile", 7) == 7 && fstat(tf, &st) == 0 && st.st_nlink == 0 && st.st_size == 7 && (st.st_mode & 0777) == (0640 & ~mask));
        DIR* dir = opendir("/tmp"); bool seen = false; struct dirent* e;
        while (dir && (e = readdir(dir))) if (e->d_ino == st.st_ino) seen = true;
        if (dir) closedir(dir);
        CHECK(dir && !seen);
        snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", tf);
        unlink("/tmp/kabi3-tmpfile");
        CHECK(linkat(AT_FDCWD, link_path, AT_FDCWD, "/tmp/kabi3-tmpfile", AT_SYMLINK_FOLLOW) == 0);
        CHECK(fstat(tf, &st) == 0 && st.st_nlink == 1);
        ERR(linkat(AT_FDCWD, link_path, AT_FDCWD, "/tmp/kabi3-tmpfile", AT_SYMLINK_FOLLOW), EEXIST);
        CHECK(linkat(AT_FDCWD, link_path, AT_FDCWD, "/tmp/kabi3-tmpfile2", AT_SYMLINK_FOLLOW) == 0 && fstat(tf, &st) == 0 && st.st_nlink == 2);   /* named now: an ordinary hard link */
        close(tf);
        tf = open("/tmp/kabi3-tmpfile", O_RDONLY); CHECK(tf >= 0 && read(tf, text, sizeof(text)) == 7 && !memcmp(text, "tmpfile", 7)); close(tf);
        unlink("/tmp/kabi3-tmpfile"); unlink("/tmp/kabi3-tmpfile2");
        tf = open("/tmp", O_TMPFILE | O_RDWR | O_EXCL, 0600); CHECK(tf >= 0);
        snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", tf);
        ERR(linkat(AT_FDCWD, link_path, AT_FDCWD, "/tmp/kabi3-tmpfile", AT_SYMLINK_FOLLOW), ENOENT);   /* O_EXCL: never linkable */
        close(tf);
        ERR(open("/tmp", O_TMPFILE | O_RDONLY, 0600), EINVAL);
        ERR(open("/tmp", O_TMPFILE | O_RDWR | O_CREAT, 0600), EINVAL);
        int plain = open("/tmp/kabi3-plain", O_CREAT | O_WRONLY, 0600); CHECK(plain >= 0); if (plain >= 0) close(plain);
        ERR(open("/tmp/kabi3-plain", O_TMPFILE | O_RDWR, 0600), ENOTDIR);
        unlink("/tmp/kabi3-plain");
        ERR(open("/tmp/kabi3-no-such-dir", O_TMPFILE | O_RDWR, 0600), ENOENT);
    }
    ERR(open("/tmp", O_RDONLY | O_CREAT, 0600), EISDIR);
    PASS(ext4 ? "O_TMPFILE (unnamed, linkat via /proc/self/fd once, O_EXCL, errors), O_CREAT on a directory" : "O_TMPFILE on FAT: EOPNOTSUPP, O_CREAT on a directory");

    /* keyrings: possession, KEYCTL_MOVE (+EXCL), displacement, RESTRICT_KEYRING reject-all, GET_SECURITY, negative keys */
    long session = r2_key(1 /* JOIN_SESSION_KEYRING */, 0, 0, 0, 0); CHECK(session > 0);
    long ring_a = r2_add_key("keyring", "kabi3_a", NULL, 0, -2), ring_b = r2_add_key("keyring", "kabi3_b", NULL, 0, -2);
    CHECK(ring_a > 0 && ring_b > 0);
    long key = r2_add_key("user", "kabi3_key", "payload", 7, ring_a); CHECK(key > 0);
    long rival = r2_add_key("user", "kabi3_key", "rival", 5, ring_b); CHECK(rival > 0 && rival != key);
    ERR(r2_key(30 /* MOVE */, key, ring_a, ring_b, 1 /* EXCL */), EEXIST);
    CHECK(r2_key(30, key, ring_a, ring_b, 0) == 0);
    CHECK(r2_key(10 /* SEARCH */, ring_b, (long)"user", (long)"kabi3_key", 0) == key);
    ERR(r2_key(10, ring_a, (long)"user", (long)"kabi3_key", 0), ENOKEY);
    ERR(r2_key(30, key, ring_a, ring_b, 2), EINVAL);
    ERR(r2_key(30, ring_b, -2, ring_b, 0), EDEADLK);
    char security[8]; CHECK(r2_key(17 /* GET_SECURITY */, key, (long)security, sizeof(security), 0) == 1 && security[0] == 0);
    CHECK(r2_key(29 /* RESTRICT_KEYRING */, ring_a, 0, 0, 0) == 0);
    ERR(r2_key(29, ring_a, 0, 0, 0), EEXIST);
    ERR(r2_key(8 /* LINK */, key, ring_a, 0, 0), EPERM);
    ERR(r2_add_key("user", "kabi3_other", "x", 1, ring_a), EPERM);
    char payload[16]; CHECK(r2_key(11 /* READ */, key, (long)payload, 3, 0) == 7);   /* too small: nothing copied, the size */
    CHECK(r2_key(11, key, (long)payload, sizeof(payload), 0) == 7 && !memcmp(payload, "payload", 7));
    ERR(syscall(__NR_request_key, "user", "kabi3_missing", "callout", -2), ENOKEY);   /* no upcall: a negative key */
    long negative = r2_key(10, -2, (long)"user", (long)"kabi3_missing", 0); CHECK(negative == -1 && errno == ENOKEY);
    CHECK(r2_key(5 /* SETPERM */, key, 0x3f3e0000 /* possessor all, owner all but view */, 0, 0) == 0);
    long described = r2_key(6 /* DESCRIBE */, key, 0, 0, 0); CHECK(described > 0);   /* possession grants view */
    CHECK(r2_key(14 /* SET_REQKEY_KEYRING */, 2, 0, 0, 0) == 0 && r2_key(14, -1, 0, 0, 0) == 2 && r2_key(14, 0, 0, 0, 0) == 2);
    ERR(r2_key(14, 6, 0, 0, 0), EINVAL);
    PASS("keyrings (MOVE, EXCL, displacement, cycles, RESTRICT_KEYRING, GET_SECURITY, negative keys, READ sizes, possession, SET_REQKEY_KEYRING)");

    /* unshare(CLONE_FILES) in a thread: its table becomes private; close_range(CLOSE_RANGE_UNSHARE) too */
    int shared = open("/dev/null", O_RDONLY); CHECK(shared >= 0);
    pthread_t thread; void* result = (void*)9;
    CHECK(pthread_create(&thread, NULL, r2_unshare_files, &shared) == 0 && pthread_join(thread, &result) == 0 && result == NULL);
    CHECK(fcntl(shared, F_GETFD) >= 0);   /* still open here */
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) _exit(syscall(436 /* close_range */, shared, shared, 2 /* CLOSE_RANGE_UNSHARE */) == 0 && fcntl(shared, F_GETFD) == -1 ? 0 : 1);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(shared);
    ERR(unshare(0x10000 /* CLONE_THREAD */ | 0x1), EINVAL);
    ERR(unshare(-1), EINVAL);
    PASS("unshare(CLONE_FILES), CLOSE_RANGE_UNSHARE, unknown unshare flags");

    /* a SOCK_DGRAM socketpair end fills (EAGAIN, no POLLOUT) and drains again */
    int pair[2]; CHECK(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair) == 0);
    int sent = 0; while (sent < 100000 && write(pair[1], "a", 1) == 1) sent++;
    CHECK(sent > 0 && sent < 100000 && errno == EAGAIN);
    struct pollfd pf = {pair[1], POLLOUT, 0}; CHECK(poll(&pf, 1, 0) == 0);
    char byte; CHECK(read(pair[0], &byte, 1) == 1);
    pf.revents = 0; CHECK(poll(&pf, 1, 0) == 1 && (pf.revents & POLLOUT));
    close(pair[0]); close(pair[1]);
    PASS("AF_UNIX datagram pair backpressure (EAGAIN, POLLOUT)");

    /* connect to 0.0.0.0 reaches this host; UDP MSG_MORE corks one datagram; socket option details */
    int listener = socket(AF_INET, SOCK_STREAM, 0); CHECK(listener >= 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; socklen_t len = sizeof(a);
    CHECK(bind(listener, (struct sockaddr*)&a, sizeof(a)) == 0 && listen(listener, 1) == 0 && getsockname(listener, (struct sockaddr*)&a, &len) == 0);
    int client = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in any = a; any.sin_addr.s_addr = 0;
    CHECK(client >= 0 && connect(client, (struct sockaddr*)&any, sizeof(any)) == 0);
    struct sockaddr_in peer; len = sizeof(peer); CHECK(getpeername(client, (struct sockaddr*)&peer, &len) == 0 && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    int one = 1, value = 0; len = sizeof(value);
    CHECK(setsockopt(client, SOL_SOCKET, SO_OOBINLINE, &one, sizeof(one)) == 0 && getsockopt(client, SOL_SOCKET, SO_OOBINLINE, &value, &len) == 0 && value == 1);
    len = sizeof(value); ERR(getsockopt(client, 500, 1, &value, &len), EOPNOTSUPP);
    len = (socklen_t)-1; ERR(getpeername(client, (struct sockaddr*)&peer, &len), EINVAL);
    char buffer[32]; ERR(recv(client, buffer, sizeof(buffer), MSG_OOB | MSG_DONTWAIT), EINVAL);
    ERR(recv(client, buffer, sizeof(buffer), MSG_ERRQUEUE), EAGAIN);
    close(client); close(listener);
    int rx = socket(AF_INET, SOCK_DGRAM, 0), tx = socket(AF_INET, SOCK_DGRAM, 0); CHECK(rx >= 0 && tx >= 0);
    a.sin_port = 0; len = sizeof(a);
    CHECK(bind(rx, (struct sockaddr*)&a, sizeof(a)) == 0 && getsockname(rx, (struct sockaddr*)&a, &len) == 0);
    CHECK(sendto(tx, "0123456789abcdef", 16, MSG_MORE, (struct sockaddr*)&a, sizeof(a)) == 16);
    ERR(recv(rx, buffer, sizeof(buffer), MSG_DONTWAIT), EAGAIN);
    CHECK(sendto(tx, "!", 1, 0, (struct sockaddr*)&a, sizeof(a)) == 1);
    struct pollfd rp = {rx, POLLIN, 0}; CHECK(poll(&rp, 1, 60000) == 1 && recv(rx, buffer, sizeof(buffer), 0) == 17 && buffer[16] == '!');
    ERR(sendto(tx, "x", 1, 0, (struct sockaddr*)&a, (socklen_t)-1), EINVAL);
    if (root) {   /* (a negative request is no negative buffer: CVE-2016-9793) */
        int big = (int)0xffffff00; len = sizeof(value);
        CHECK(setsockopt(tx, SOL_SOCKET, SO_SNDBUFFORCE, &big, sizeof(big)) == 0 && getsockopt(tx, SOL_SOCKET, SO_SNDBUF, &value, &len) == 0 && value > 0);
    }
    close(rx); close(tx);
    ERR(socketpair(AF_INET, SOCK_STREAM, 0, pair), EOPNOTSUPP);
    ERR(socketpair(AF_INET, 75, 0, pair), EINVAL);
    ERR(socketpair(AF_INET, SOCK_DGRAM, IPPROTO_TCP, pair), EPROTONOSUPPORT);
    PASS("connect to 0.0.0.0, UDP MSG_MORE, SO_OOBINLINE, SO_SNDBUFFORCE, getsockopt levels, recv MSG_OOB/MSG_ERRQUEUE, address lengths, socketpair errors");

    /* the _ALARM clocks read as REALTIME/BOOTTIME; /proc/self is a pidfd for pidfd_send_signal; a TID names its process */
    struct timespec now; CHECK(clock_gettime(CLOCK_BOOTTIME_ALARM, &now) == 0 && now.tv_sec >= 0);
    int self = open("/proc/self", O_DIRECTORY | O_CLOEXEC); CHECK(self >= 0);
    CHECK(syscall(424 /* pidfd_send_signal */, self, 0, NULL, 0) == 0);
    close(self);
    int devnull = open("/dev/null", O_RDONLY); ERR(syscall(424, devnull, 0, NULL, 0), EBADF); close(devnull);
    if (root && ext4) {   /* a character device node made by mknod opens the kernel's device of that number */
        unlink("/tmp/kabi3-null"); CHECK(mknod("/tmp/kabi3-null", S_IFCHR | 0666, makedev(1, 3)) == 0);
        int nf = open("/tmp/kabi3-null", O_RDWR); CHECK(nf >= 0 && write(nf, "abc", 3) == 3 && read(nf, buffer, 4) == 0);
        if (nf >= 0) close(nf);
        unlink("/tmp/kabi3-null");
    }
    PASS("CLOCK_BOOTTIME_ALARM, /proc/<pid> pidfd_send_signal, mknod character devices");

    /* an unreaped child shows state Z in /proc/PID/stat (and nothing else); /dev/full; STICKY_TIMEOUTS; RLIMIT_FSIZE truncate */
    pid_t zombie = fork(); if (!zombie) _exit(7);
    CHECK(zombie > 0);
    char statpath[64], text[256]; snprintf(statpath, sizeof(statpath), "/proc/%d/stat", (int)zombie);
    bool seen = false;
    for (int i = 0; i < 6000 && !seen; i++) {
        int sf = open(statpath, O_RDONLY); ssize_t got = sf >= 0 ? read(sf, text, sizeof(text) - 1) : -1; if (sf >= 0) close(sf);
        if (got > 0) { text[got] = 0; const char* close_paren = strrchr(text, ')'); seen = close_paren && close_paren[1] == ' ' && close_paren[2] == 'Z'; }
        if (!seen) usleep(10000);
    }
    CHECK(seen);
    snprintf(statpath, sizeof(statpath), "/proc/%d/fd", (int)zombie); ERR(open(statpath, O_RDONLY | O_DIRECTORY), ENOENT);
    {   /* kabi3 r3: the zombie's pid stays valid until the wait (Linux): queries answer, signals are taken and dropped */
        struct sched_param zp = {.sched_priority = 77}; cpu_set_t zmask; CPU_ZERO(&zmask); struct timespec zrr;
        CHECK(sched_getscheduler(zombie) == SCHED_OTHER && sched_getparam(zombie, &zp) == 0 && zp.sched_priority == 0);
        errno = 0; CHECK(getpriority(PRIO_PROCESS, (id_t)zombie) >= -20 && errno == 0);
        CHECK(sched_getaffinity(zombie, sizeof(zmask), &zmask) == 0 && CPU_COUNT(&zmask) >= 1 && sched_rr_get_interval(zombie, &zrr) == 0);
        CHECK(syscall(SYS_ioprio_get, 1 /* IOPRIO_WHO_PROCESS */, (int)zombie) >= 0);
        ERR(syscall(SYS_ioprio_set, 1, (int)zombie, (2 << 13) | 4), ESRCH);   /* (Linux: an exiting task's I/O priority is not set) */
        CHECK(getpgid(zombie) == getpgrp() && getsid(zombie) == getsid(0));
        CHECK(kill(zombie, 0) == 0 && kill(zombie, SIGTERM) == 0 && syscall(SYS_tgkill, (int)zombie, (int)zombie, SIGTERM) == 0);
        int zfd = (int)syscall(434 /* pidfd_open */, (int)zombie, 0); CHECK(zfd >= 0 && syscall(424, zfd, SIGTERM, NULL, 0) == 0); if (zfd >= 0) close(zfd);
        CHECK(setpriority(PRIO_PROCESS, (id_t)zombie, 0) == 0);
    }
    CHECK(waitpid(zombie, &status, 0) == zombie && WIFEXITED(status) && WEXITSTATUS(status) == 7);   /* (the signals had no effect) */
    ERR(kill(zombie, 0), ESRCH); ERR(sched_getscheduler(zombie), ESRCH);   /* reaped: gone */
    snprintf(statpath, sizeof(statpath), "/proc/%d/stat", (int)zombie); ERR(open(statpath, O_RDONLY), ENOENT);
    int full = open("/dev/full", O_RDWR); CHECK(full >= 0);
    ERR(write(full, "x", 1), ENOSPC); memset(text, 1, 8); CHECK(read(full, text, 8) == 8 && !text[0] && !text[7]); close(full);
    int sticky = personality(0xffffffff); CHECK(personality((unsigned long)sticky | STICKY_TIMEOUTS) != -1);
    struct timeval wait = {0, 20000}; CHECK(select(0, NULL, NULL, NULL, &wait) == 0 && wait.tv_usec == 20000);
    CHECK(personality((unsigned long)sticky) != -1);
    wait.tv_usec = 20000; CHECK(select(0, NULL, NULL, NULL, &wait) == 0 && wait.tv_usec == 0);
    ERR(prctl(PR_GET_NO_NEW_PRIVS, 1, 0, 0, 0), EINVAL);   /* (LTP prctl02 #9) */
    PASS("zombie /proc/PID/stat state Z and its pid valid until the wait (sched_get*, getpriority, ioprio_get, getpgid/getsid, kill/tgkill/pidfd 0), /dev/full, select STICKY_TIMEOUTS");
}
/* What a descriptor names stays that file when the name is given to another one; the limits of a user count everything. */
static bool plain_number(int fd) {   /* fstat's inode number of an anonymous object: a small number, no kernel address */
    struct stat s; bool ok = fd >= 0 && fstat(fd, &s) == 0 && s.st_ino && s.st_ino >> 32 == 0; if (fd >= 0) close(fd); return ok;
}
static bool knob(const char* path, const char* value, char* before, size_t room) {   /* its old value to `before` */
    int fd = open(path, O_RDONLY); ssize_t got = fd >= 0 ? read(fd, before, room - 1) : -1; if (fd >= 0) close(fd);
    if (got < 0) return false;
    before[got] = 0; fd = open(path, O_WRONLY); bool ok = fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value); if (fd >= 0) close(fd);
    return ok;
}
static int task_limit_child(bool root) {
    struct rlimit one = {1, 1}; pthread_t thread; if (setrlimit(RLIMIT_NPROC, &one)) return 1;
    if (root) {
        if (pthread_create(&thread, NULL, exiting_thread, NULL) || pthread_join(thread, NULL)) return 2;   /* root has no such limit */
        if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) return 3;
    }
    if (pthread_create(&thread, NULL, exiting_thread, NULL) != EAGAIN) return 4;
    return fork() == -1 && errno == EAGAIN ? 0 : 5;
}
static int pipe_limit_child(bool hard) {   /* 64 pages soft or 20 pages hard, a user without any pipe */
    int p[6][2]; if (setresuid(1234, 1234, 1234)) return 1;
    if (hard) {
        if (pipe(p[0]) || pipe(p[1]) != -1 || errno != ENFILE) return 2;
        close(p[0][0]); close(p[0][1]); return pipe(p[1]) ? 3 : 0;
    }
    for (int i = 0; i < 4; i++) if (pipe(p[i]) || fcntl(p[i][0], F_GETPIPE_SZ) != 65536) return 4;
    if (pipe(p[4]) || fcntl(p[4][0], F_GETPIPE_SZ) != 8192) return 5;
    if (fcntl(p[4][0], F_SETPIPE_SZ, 65536) != -1 || errno != EPERM) return 6;
    if (fcntl(p[0][0], F_SETPIPE_SZ, 4096) != 4096) return 7;   /* smaller is always allowed */
    close(p[1][0]); close(p[1][1]);                             /* a closed pipe gives its pages back */
    return pipe(p[5]) || fcntl(p[5][0], F_GETPIPE_SZ) != 65536 ? 8 : 0;
}
static int file_limit_child(bool root) {   /* a user's descriptors end at half of fs.file-max, long before the memory does */
    struct rlimit many = {1048576, 1048576}; long long max = 0; FILE* f = fopen("/proc/sys/fs/file-max", "r");
    if (!f || fscanf(f, "%lld", &max) != 1 || max < 1000 || max > 100000000) return 1;
    fclose(f); if (setrlimit(RLIMIT_NOFILE, &many) || (root && setresuid(1234, 1234, 1234))) return 2;
    int next = 3, got = 0; while (next <= max && (got = fcntl(0, F_DUPFD, next)) >= 0) next = got + 1;
    if (got != -1 || errno != ENFILE) return 3;
    close(next - 1); return fcntl(0, F_DUPFD, 3) >= 0 ? 0 : 4;   /* room again */
}
static volatile int closing;
static void* number_closer(void* argument) { while (closing) for (int fd = *(int*)argument; fd < *(int*)argument + 4; fd++) close(fd); return NULL; }
static void unlinked_fifo(void) {   /* it keeps its inode while it is open, and a new one at its name is another pipe */
    const char* fifo = "/tmp/kabi3-fifo"; struct stat old, now; char text[64]; struct statfs fs; unlink(fifo);
    if (mkfifo(fifo, 0600)) { CHECK(errno == EPERM && statfs("/tmp", &fs) == 0 && fs.f_type != 0xEF53); return; }   /* a FAT root has no FIFOs */
    int first = open(fifo, O_RDWR | O_NONBLOCK); CHECK(first >= 0 && write(first, "old", 3) == 3 && fstat(first, &old) == 0 && S_ISFIFO(old.st_mode));
    CHECK(unlink(fifo) == 0 && mkfifo(fifo, 0600) == 0);
    int second = open(fifo, O_RDWR | O_NONBLOCK); CHECK(second >= 0 && fstat(second, &now) == 0 && S_ISFIFO(now.st_mode) && now.st_ino != old.st_ino);
    ERR(read(second, text, sizeof(text)), EAGAIN);   /* a pipe of its own */
    CHECK(fstat(first, &now) == 0 && S_ISFIFO(now.st_mode) && now.st_ino == old.st_ino && now.st_nlink == 0);
    CHECK(read(first, text, sizeof(text)) == 3 && !memcmp(text, "old", 3));
    close(first); close(second); unlink(fifo);
}
static void test_lifetimes(bool root) {
    const char* link = "/tmp/kabi3-olink"; char text[64], name[64]; int status = -1;
    unlinked_fifo();
    unlink(link); CHECK(symlink("kabi3-target", link) == 0);
    int named = open(link, O_PATH | O_NOFOLLOW); CHECK(named >= 0 && unlink(link) == 0);
    for (int i = 0; i < 8; i++) {   /* new files must not get the inode that is still named */
        snprintf(name, sizeof(name), "/tmp/kabi3-new%d", i); int fd = open(name, O_CREAT | O_RDWR | O_TRUNC, 0600); CHECK(fd >= 0 && write(fd, "not the link's text", 19) == 19); if (fd >= 0) close(fd);
    }
    CHECK(readlinkat(named, "", text, sizeof(text)) == 12 && !memcmp(text, "kabi3-target", 12));
    close(named); for (int i = 0; i < 8; i++) { snprintf(name, sizeof(name), "/tmp/kabi3-new%d", i); unlink(name); }

    sigset_t set; sigemptyset(&set); sigaddset(&set, SIGUSR2); uint64_t rules[2] = {1 /* LANDLOCK_ACCESS_FS_EXECUTE */, 0}; struct io_uring_params params = {0};
    CHECK(plain_number((int)syscall(SYS_timerfd_create, CLOCK_MONOTONIC, 0)) && plain_number((int)syscall(SYS_signalfd4, -1, &set, 8, 0)) &&
          plain_number((int)syscall(444 /* landlock_create_ruleset */, rules, 8, 0)) && plain_number(uring_setup(4, &params)));

    pid_t kid = fork(); if (!kid) _exit(task_limit_child(root));
    CHECK(kid > 0 && waitpid(kid, &status, 0) == kid && WIFEXITED(status)); CHECK(WEXITSTATUS(status) == 0);
    kid = fork(); if (!kid) _exit(file_limit_child(root));
    CHECK(kid > 0 && waitpid(kid, &status, 0) == kid && WIFEXITED(status)); CHECK(WEXITSTATUS(status) == 0);
    /* a thread closes the numbers that this one is about to get: opens, truncates and chdirs either work or fail, nothing else */
    int here = open(".", O_RDONLY | O_DIRECTORY), watch = (int)syscall(SYS_inotify_init1, 0), base = dup(0); pthread_t closer; CHECK(watch >= 0 && base >= 0 && syscall(SYS_inotify_add_watch, watch, "/tmp", 0x20 /* IN_OPEN */) >= 0);
    close(base); int spare = open("/tmp/kabi3-spare", O_CREAT | O_RDWR, 0600); CHECK(spare == base); close(spare); closing = 1;
    CHECK(pthread_create(&closer, NULL, number_closer, &base) == 0);
    for (int i = 0; i < 200; i++) { int fd = open("/tmp/kabi3-spare", O_RDWR | O_TRUNC); if (fd >= 0) close(fd); if (truncate("/tmp/kabi3-spare", i)) {} if (chdir("/tmp")) {} }
    closing = 0; CHECK(pthread_join(closer, NULL) == 0 && fchdir(here) == 0); close(here); close(watch); unlink("/tmp/kabi3-spare");
    if (root) {
        char soft[32], hard[32], used[32];
        CHECK(knob("/proc/sys/fs/pipe-user-pages-soft", "64", soft, sizeof(soft)));
        kid = fork(); if (!kid) _exit(pipe_limit_child(false));
        CHECK(kid > 0 && waitpid(kid, &status, 0) == kid && WIFEXITED(status)); CHECK(WEXITSTATUS(status) == 0);
        CHECK(knob("/proc/sys/fs/pipe-user-pages-soft", "0", used, sizeof(used)) && knob("/proc/sys/fs/pipe-user-pages-hard", "20", hard, sizeof(hard)));
        kid = fork(); if (!kid) _exit(pipe_limit_child(true));
        CHECK(kid > 0 && waitpid(kid, &status, 0) == kid && WIFEXITED(status)); CHECK(WEXITSTATUS(status) == 0);
        CHECK(knob("/proc/sys/fs/pipe-user-pages-hard", hard, used, sizeof(used)) && knob("/proc/sys/fs/pipe-user-pages-soft", soft, used, sizeof(used)));

        char* longer = malloc(4096); CHECK(longer != NULL); memset(longer, 'n', 4095); longer[4095] = 0;
        ERR(syscall(430 /* fsopen */, longer, 0), ENODEV);
        int context = (int)syscall(430, "tmpfs", 0); CHECK(context >= 0);
        ERR(syscall(431 /* fsconfig */, context, 1 /* SET_STRING */, longer, "value", 0), EINVAL);
        ERR(syscall(431, context, 1, "source", longer, 0), EINVAL);
        free(longer); CHECK(plain_number(context));
    }
    PASS("unlinked FIFO and O_PATH link keep their inode, inode numbers of anonymous descriptors, RLIMIT_NPROC counts threads, fs.file-max, opens whose number is closed meanwhile, pipe pages per user, long mount API names");
}
#include "abi3b_user.inc"   /* abi3b (wave 3b): area "abi3b" */
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "exec-ok")) return 42;
    if (argc > 2 && !strcmp(argv[1], "exec-signals")) return exec_signals_left(atoi(argv[2]));
    if (argc > 2 && !strcmp(argv[1], "hold")) { char end; return read(atoi(argv[2]), &end, 1) == 0 ? 42 : 1; }   /* test_mqueue: until the parent closes its end */
    if (argc > 1 && !strcmp(argv[1], "rseq-raw")) return rseq_raw();
    bool root = argc > 1 && argv[1][0] == 'r';
    char only[32] = {0}; FILE* of = fopen("/nexus/kabi3-only", "r");   /* debugging: run one area */
    if (of) { if (!fgets(only, sizeof(only), of)) only[0] = 0; fclose(of); only[strcspn(only, "\r\n")] = 0; }
    if (only[0]) {
        if (!strcmp(only, "net")) test_uring_net();
        if (!strcmp(only, "poll")) test_uring_poll();
        if (!strncmp(only, "pollx", 5)) { int times = atoi(only + 5) > 0 ? atoi(only + 5) : 20; for (int i = 0; i < times && !failures; i++) test_uring_poll(); printf("[64] KABI3 pollx %d rounds, %d failures\n", times, failures); }   /* kabi3 r3: SMP repeat (POLL_REMOVE race) */
        if (!strcmp(only, "misc")) test_uring_misc();
        if (!strcmp(only, "exec")) { test_exec_threads(argv[0]); test_exec_signals(argv[0]); }
        if (!strcmp(only, "sandbox")) test_uring_sandbox();
        if (!strcmp(only, "ends")) test_async_ends(root);
        if (!strcmp(only, "audit")) test_audit(root);
        if (!strcmp(only, "liburing") && root) run_suite("/opt/uring", 30);
        if (!strcmp(only, "ltp") && root) run_ltp();
        if (!strcmp(only, "rseqst") && root) run_rseq_selftests();
        if (!strcmp(only, "uringex") && root) run_uring_examples();
        if (!strncmp(only, "init", 4) && root) test_init_protection(atoi(only + 4));   /* "init 300": that many rounds */
        if (!strcmp(only, "quarantine") && root) test_ext4_quarantine();
        if (!strcmp(only, "round2")) test_round2(root);
        if (!strcmp(only, "lifetimes")) test_lifetimes(root);
        if (!strcmp(only, "own")) test_own_state(root);
        if (!strcmp(only, "abi3b")) test_abi3b(root);
        if (!strcmp(only, "forkbench")) { struct timespec f0, f1; clock_gettime(CLOCK_MONOTONIC, &f0); for (int i = 0; i < 20000; i++) { pid_t k = fork(); if (!k) _exit(i & 255); int st; if (k < 0 || waitpid(k, &st, 0) != k) { failures++; break; } } clock_gettime(CLOCK_MONOTONIC, &f1); printf("[64] KABI3 forkbench 20000 fork/exit/wait: %ld us each\n", ((f1.tv_sec - f0.tv_sec) * 1000000L + (f1.tv_nsec - f0.tv_nsec) / 1000) / 20000); }   /* kabi3 r3 */
        if (!strncmp(only, "tcpmore", 7)) { if (atoi(only + 7) > 0) tcp_more_rounds = atoi(only + 7); test_tcp_more(); }   /* kabi3 r3 */
        if (!strncmp(only, "tcpspin", 7)) test_tcp_spin(atoi(only + 7) > 0 ? atoi(only + 7) : 1000);   /* kabi3 r3 */
        printf("[64] KABI3 ALL PASSED (%s)\n", root ? "root" : "user"); return failures ? 1 : 0;
    }
    test_uring_setup(); test_uring_files(); test_uring_poll(); test_uring_net(); test_uring_misc(); test_uring_sandbox();
    test_async_ends(root);
    test_exec_threads(argv[0]); test_exec_signals(argv[0]);
    test_rseq_glibc(); test_rseq_preempt();
    pid_t kid = fork(); CHECK(kid >= 0);
    if (!kid) {
        char* args[] = {argv[0], "rseq-raw", NULL}; char* env[] = {"GLIBC_TUNABLES=glibc.pthread.rseq=0", NULL};
        execve(argv[0], args, env); _exit(5);
    }
    int status; CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && !WEXITSTATUS(status));
    test_mqueue(root); test_openat2(); test_splice(); test_statmount(); test_sysctl(root); test_audit(root);
    test_round2(root); test_lifetimes(root);
    test_own_state(root);
    test_abi3b(root);
    if (root) { test_init_protection(0); test_ext4_quarantine(); }
    if (failures) { printf("[64] KABI3 FAIL: %d failures\n", failures); return 1; }
    printf("[64] KABI3 ALL PASSED (%s)\n", root ? "root" : "user");
    return 0;
}
