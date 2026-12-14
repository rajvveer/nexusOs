/* gameio-probe: what SDL2's Linux joystick code (no udev) needs from the kernel, checked directly
 * (tests/test_wine_io_pad.py runs it before the Wine programs; built there with zig, not part of the system image).
 *
 *   gameio-probe [SECONDS]
 *
 * Prints "GP ..." lines: /dev/input's modification time (SDL rescans the folder when it changes), every
 * /dev/input/event* node (st_rdev, open, JSIOCGNAME must fail on an event node, EVIOCGID/EVIOCGNAME, key/abs bits ->
 * "joystick" by SDL's rule: ABS_X + ABS_Y and one of BTN_TRIGGER, BTN_A, BTN_1), and for SECONDS (default 0) the inotify
 * events of /dev/input (IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB, as SDL watches) plus the folder's time after each.
 * Ends with "GP DONE". */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/joystick.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define BIT(array, n) ((array[(n) / 8] >> ((n) % 8)) & 1)
static void folder_time(const char* when) {
    struct stat st;
    if (stat("/dev/input", &st)) printf("GP dir %s stat failed: %s\n", when, strerror(errno));
    else printf("GP dir %s mtime=%lld.%09ld ctime=%lld mode=%o\n", when, (long long)st.st_mtim.tv_sec, st.st_mtim.tv_nsec, (long long)st.st_ctim.tv_sec, st.st_mode);
}
static void scan(void) {
    DIR* d = opendir("/dev/input");
    if (!d) { printf("GP opendir /dev/input: %s\n", strerror(errno)); return; }
    for (struct dirent* e; (e = readdir(d));) {
        if (strncmp(e->d_name, "event", 5) && strncmp(e->d_name, "js", 2)) continue;
        char path[300], name[128] = ""; snprintf(path, sizeof(path), "/dev/input/%s", e->d_name); struct stat st; memset(&st, 0, sizeof(st));
        int statted = stat(path, &st), fd = open(path, O_RDONLY | O_CLOEXEC), rw = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) { printf("GP node %s stat=%d rdev=%u:%u open: %s\n", path, statted, major(st.st_rdev), minor(st.st_rdev), strerror(errno)); continue; }
        char js[128] = ""; int js_result = ioctl(fd, JSIOCGNAME(sizeof(js)), js); int js_errno = errno;
        struct input_id id; memset(&id, 0, sizeof(id)); int id_result = ioctl(fd, EVIOCGID, &id), name_result = ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        unsigned char ev[(EV_MAX + 8) / 8] = {0}, key[(KEY_MAX + 8) / 8] = {0}, abs[(ABS_MAX + 8) / 8] = {0}, ff[(FF_MAX + 8) / 8] = {0};
        int bits = ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev) >= 0 && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key) >= 0 && ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) >= 0;
        ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff)), ff);
        int joystick = bits && BIT(ev, EV_ABS) && BIT(abs, ABS_X) && BIT(abs, ABS_Y) && (BIT(key, BTN_TRIGGER) || BIT(key, BTN_A) || BIT(key, BTN_1));
        printf("GP node %s stat=%d rdev=%u:%u mode=%o rw=%s JSIOCGNAME=%d(%s) EVIOCGID=%d %04x:%04x:%04x bus=%u EVIOCGNAME=%d \"%s\" bits=%d joystick=%d rumble=%d\n", path, statted,
               major(st.st_rdev), minor(st.st_rdev), st.st_mode, rw >= 0 ? "ok" : strerror(errno), js_result, js_result < 0 ? strerror(js_errno) : js, id_result, id.vendor, id.product, id.version, id.bustype,
               name_result, name, bits, joystick, BIT(ff, FF_RUMBLE));
        close(fd); if (rw >= 0) close(rw);
    }
    closedir(d);
}
int main(int argc, char** argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 0;
    folder_time("start"); scan();
    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC), watch = in >= 0 ? inotify_add_watch(in, "/dev/input", IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB) : -1;
    printf("GP inotify fd=%d watch=%d%s%s\n", in, watch, in < 0 || watch < 0 ? " error=" : "", in < 0 || watch < 0 ? strerror(errno) : ""); fflush(stdout);
    time_t end = time(NULL) + seconds;
    while (seconds > 0 && time(NULL) < end) {
        struct pollfd p = {in, POLLIN, 0}; char buffer[4096];
        if (in < 0 || poll(&p, 1, 500) <= 0) continue;
        ssize_t got = read(in, buffer, sizeof(buffer));
        for (ssize_t at = 0; at + (ssize_t)sizeof(struct inotify_event) <= got;) {
            struct inotify_event* e = (struct inotify_event*)(buffer + at);
            printf("GP inotify event mask=0x%x name=%s\n", e->mask, e->len ? e->name : ""); at += (ssize_t)sizeof(*e) + e->len;
        }
        folder_time("after-event"); scan(); fflush(stdout);
    }
    folder_time("end"); printf("GP DONE\n"); fflush(stdout);
    return 0;
}
