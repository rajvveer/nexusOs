/* A stand-in for /usr/bin/pipewire and /usr/bin/wireplumber in tests/test_aurora_sessions.py (desk3b): the session agent's
 * media supervision (nexus_session_user.c) is checked on a pkg base without PipeWire installed. By argv[0]:
 *   pipewire     listens on $XDG_RUNTIME_DIR/pipewire-0 (a stale socket is replaced) and accepts forever
 *   wireplumber  connects to $XDG_RUNTIME_DIR/pipewire-0 once, then waits forever
 * Each prints "FAKEMEDIA <name> uid=U runtime=DIR bus=0|1 connected=0|1" on its stderr (the serial console). */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char** argv) {
    (void)argc; const char* name = strrchr(argv[0], '/'); name = name ? name + 1 : argv[0];
    const char* run = getenv("XDG_RUNTIME_DIR"); const char* bus = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!run || run[0] != '/') { fprintf(stderr, "FAKEMEDIA %s no XDG_RUNTIME_DIR\n", name); return 1; }
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if ((size_t)snprintf(a.sun_path, sizeof(a.sun_path), "%s/pipewire-0", run) >= sizeof(a.sun_path)) return 1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (fd < 0) return 1;
    if (!strcmp(name, "pipewire")) {
        unlink(a.sun_path);
        if (bind(fd, (struct sockaddr*)&a, sizeof(a)) || listen(fd, 8)) { fprintf(stderr, "FAKEMEDIA pipewire bind: %s\n", strerror(errno)); return 1; }
        fprintf(stderr, "FAKEMEDIA pipewire uid=%u runtime=%s bus=%d connected=0\n", (unsigned)getuid(), run, bus != NULL);
        for (;;) { int c = accept(fd, NULL, NULL); if (c >= 0) close(c); else if (errno != EINTR) pause(); }
    }
    int connected = !connect(fd, (struct sockaddr*)&a, sizeof(a));
    fprintf(stderr, "FAKEMEDIA %s uid=%u runtime=%s bus=%d connected=%d\n", name, (unsigned)getuid(), run, bus != NULL, connected);
    for (;;) pause();
}
