/* camtest: camera privacy test client (tests/test_aurora_privacy.py, desk3b).
 *   camtest open           open /dev/video0 once: "CAMTEST open ok" or "CAMTEST open errno=N"
 *   camtest hold SECONDS   open, stream (MMAP, 2 buffers) and keep reading frames for SECONDS; a revoked handle
 *                          (Privacy & Security: the kernel's ENODEV / POLLERR|POLLHUP) is reported and the program runs on:
 *                          "CAMTEST revoked frames=N errno=E", at the end "CAMTEST alive frames=N revoked=0|1"
 *   camtest rules          the kernel's refusal count (prctl PR_NEXUS_CAMERA 0) and that a user may not set rules (EPERM) */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#define PR_NEXUS_CAMERA 0x4E585302
static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void out(const char* format, int a, int b, int c) { printf(format, a, b, c); printf("\n"); fflush(stdout); }

static int hold(double seconds) {
    int fd = open("/dev/video0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { out("CAMTEST open errno=%d", errno, 0, 0); return 1; }
    struct v4l2_requestbuffers rb = {.count = 2, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (ioctl(fd, VIDIOC_REQBUFS, &rb) || rb.count < 1) { out("CAMTEST reqbufs errno=%d", errno, 0, 0); return 1; }
    for (unsigned i = 0; i < rb.count; i++) {
        struct v4l2_buffer b = {.index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        if (ioctl(fd, VIDIOC_QUERYBUF, &b)) { out("CAMTEST querybuf errno=%d", errno, 0, 0); return 1; }
        if (mmap(NULL, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset) == MAP_FAILED) { out("CAMTEST mmap errno=%d", errno, 0, 0); return 1; }
        if (ioctl(fd, VIDIOC_QBUF, &b)) { out("CAMTEST qbuf errno=%d", errno, 0, 0); return 1; }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type)) { out("CAMTEST streamon errno=%d", errno, 0, 0); return 1; }
    out("CAMTEST streaming buffers=%d", (int)rb.count, 0, 0);
    int frames = 0, revoked = 0; long long end = now_ms() + (long long)(seconds * 1000), said = now_ms();
    while (now_ms() < end) {
        struct pollfd p = {fd, POLLIN, 0}; int n = poll(&p, 1, 200);
        if (n < 0 && errno != EINTR) break;
        if (!revoked && n > 0 && (p.revents & (POLLERR | POLLHUP))) {
            struct v4l2_capability cap; int error = ioctl(fd, VIDIOC_QUERYCAP, &cap) ? errno : 0;
            revoked = 1; out("CAMTEST revoked frames=%d errno=%d", frames, error, 0);
        } else if (!revoked && n > 0 && (p.revents & POLLIN)) {
            struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
            if (ioctl(fd, VIDIOC_DQBUF, &b)) { if (errno == ENODEV) { revoked = 1; out("CAMTEST revoked frames=%d errno=%d", frames, ENODEV, 0); } continue; }
            frames++; ioctl(fd, VIDIOC_QBUF, &b);
        }
        if (revoked) usleep(100000);
        if (now_ms() - said >= 1000) { said = now_ms(); out("CAMTEST frames=%d revoked=%d", frames, revoked, 0); }
    }
    out("CAMTEST alive frames=%d revoked=%d", frames, revoked, 0);
    close(fd); return 0;
}
int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "open")) {
        int fd = open("/dev/video0", O_RDWR | O_CLOEXEC);
        if (fd < 0) { out("CAMTEST open errno=%d", errno, 0, 0); return 1; }
        out("CAMTEST open ok", 0, 0, 0); close(fd); return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "hold")) return hold(atof(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "rules")) {
        long count = prctl(PR_NEXUS_CAMERA, 0, 0, 0, 0); int e1 = count < 0 ? errno : 0;
        int set = prctl(PR_NEXUS_CAMERA, 1, (unsigned long)getuid(), (unsigned long)"camtest", 0) ? errno : 0;
        int clear = prctl(PR_NEXUS_CAMERA, 3, (unsigned long)getuid(), 0, 0) ? errno : 0;
        printf("CAMTEST rules count=%ld errno=%d set=%d clear=%d\n", count, e1, set, clear); fflush(stdout);
        return count >= 0 && set == EPERM && clear == EPERM ? 0 : 1;
    }
    fprintf(stderr, "usage: camtest open | hold SECONDS | rules\n"); return 2;
}
