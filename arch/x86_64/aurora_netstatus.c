/* Aurora menu-bar network status (desktop.elf): an icon left of the search item that shows whether the machine is
 * online (a running interface with an address and a default route), grey when offline, plus a "VPN" badge while a
 * WireGuard or TUN interface is up. Clicking it opens the Network settings (aurora-app network, desktop action 47).
 * The desktop also runs `aurora-app network --apply` once at startup so the saved settings (static address, DNS,
 * firewall) take effect at every boot. State is sampled at most every 2 s from /proc/net and interface ioctls, by a
 * thread: opening files waits its turn behind other programs' disk work, and the desktop must not miss frames for it.
 * A change asks the desktop to redraw the menu bar. Wired by one-line hooks in desktop.c and kernel/menubar.c. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <net/if.h>
#include <signal.h>
#include <sys/stat.h>
#include <stdint.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include "../../kernel/macui.h"
#include "aurora_netstatus.h"

static struct netstate { bool online, vpn; char address[48]; } state, shown;   /* state: the sampler's (a thread once it runs) */
static struct netstate latest; static pthread_mutex_t latest_lock = PTHREAD_MUTEX_INITIALIZER;
static int ask_fd = -1, done_fd = -1;   /* eventfds: take a sample, a sample is there */
static atomic_bool fresh;
static unsigned long long sampled_ms;
static unsigned long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned long long)t.tv_sec * 1000 + (unsigned long long)t.tv_nsec / 1000000; }

static void sample(void) {
    state.online = state.vpn = false; state.address[0] = 0;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0); if (s < 0) return;
    bool default4 = false, default6 = false;
    FILE* f = fopen("/proc/net/route", "r");
    if (f) { char l[256]; while (fgets(l, sizeof(l), f)) { char ifn[32]; unsigned dst; if (sscanf(l, "%31s %x", ifn, &dst) == 2 && !dst && strcmp(ifn, "Iface")) default4 = true; } fclose(f); }
    f = fopen("/proc/net/ipv6_route", "r");
    if (f) { char l[512]; while (fgets(l, sizeof(l), f)) if (!strncmp(l, "00000000000000000000000000000000 00", 35) && !strstr(l, " lo\n")) default6 = true; fclose(f); }
    f = fopen("/proc/net/dev", "r");
    if (f) {
        char l[512];
        while (fgets(l, sizeof(l), f)) {
            char* colon = strchr(l, ':'); if (!colon) continue; *colon = 0;
            char* name = l; while (*name == ' ') name++;
            if (!strcmp(name, "lo")) continue;
            struct ifreq q; memset(&q, 0, sizeof(q)); snprintf(q.ifr_name, sizeof(q.ifr_name), "%s", name);
            if (ioctl(s, SIOCGIFFLAGS, &q) || !(q.ifr_flags & IFF_UP)) continue;
            bool tunnel = !strncmp(name, "wg", 2) || !strncmp(name, "tun", 3) || !strncmp(name, "tap", 3);
            if (tunnel) { state.vpn = true; continue; }
            if (!(q.ifr_flags & IFF_RUNNING)) continue;
            if (!ioctl(s, SIOCGIFADDR, &q) && !state.address[0]) {
                unsigned char* a = (unsigned char*)&((struct sockaddr_in*)&q.ifr_addr)->sin_addr;
                snprintf(state.address, sizeof(state.address), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
            }
            if (default4 || default6) state.online = true;
        }
        fclose(f);
    }
    close(s);
}
static void* sampler(void* data) {
    (void)data; uint64_t n;
    while (read(ask_fd, &n, sizeof(n)) == sizeof(n)) {
        sample();
        pthread_mutex_lock(&latest_lock); latest = state; pthread_mutex_unlock(&latest_lock);
        atomic_store(&fresh, true); n = 1; if (write(done_fd, &n, sizeof(n)) != sizeof(n)) break;   /* wakes the desktop's loop */
    }
    return NULL;
}
static int sampled(int fd, uint32_t mask, void* data) { (void)mask; (void)data; uint64_t n; return read(fd, &n, sizeof(n)) == sizeof(n); }
static void sampler_start(struct wl_event_loop* loop) {
    ask_fd = eventfd(0, EFD_CLOEXEC); done_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    struct wl_event_source* source = ask_fd >= 0 && done_fd >= 0 ? wl_event_loop_add_fd(loop, done_fd, WL_EVENT_READABLE, sampled, NULL) : NULL;
    pthread_t thread; sigset_t all, before; sigfillset(&all); bool started = false;
    if (source) { pthread_sigmask(SIG_BLOCK, &all, &before); started = !pthread_create(&thread, NULL, sampler, NULL); pthread_sigmask(SIG_SETMASK, &before, NULL); }
    if (started) { pthread_detach(thread); return; }
    if (source) wl_event_source_remove(source);
    if (ask_fd >= 0) close(ask_fd);
    if (done_fd >= 0) close(done_fd);
    ask_fd = done_fd = -1;   /* the desktop samples itself, as without a loop */
}
bool aurora_netstatus_poll(void) {
    unsigned long long now = now_ms(); struct netstate next = shown; bool due = now - sampled_ms >= 2000;
    if (due) sampled_ms = now;
    if (ask_fd >= 0) {
        uint64_t one = 1; if (due && write(ask_fd, &one, sizeof(one)) != sizeof(one)) return false;
        if (!atomic_exchange(&fresh, false)) return false;
        pthread_mutex_lock(&latest_lock); next = latest; pthread_mutex_unlock(&latest_lock);
    } else if (due) { sample(); next = state; } else return false;
    bool changed = next.online != shown.online || next.vpn != shown.vpn;
    shown = next; return changed;
}
/* Draw the item ending at `right` (vertically centred on cy); returns its left edge. */
int aurora_netstatus_draw(int right, int cy) {
    if (!sampled_ms) { sampled_ms = now_ms(); sample(); shown = state; }   /* the first frame, before the thread starts */
    int x = right - 22;
    unsigned color = shown.online ? 0xFFFFFF : UI_RGB(120, 120, 126);
    /* three ascending bars (a wired/any-network glyph) */
    for (int i = 0; i < 3; i++) ui_rrect(x + 2 + i * 6, cy + 5 - (i + 1) * 4, 4, (i + 1) * 4, 1, color, shown.online || i == 0 ? 255 : 150);
    if (!shown.online) ui_line(x + 1, cy + 6, x + 18, cy - 8, 2, UI_RGB(255, 69, 58), 255);
    if (shown.vpn) {
        int w = ui_text_width("VPN", UF_SMALL) + 8; x -= w + 4;
        ui_rrect(x, cy - 7, w, 15, 4, UI_RGB(10, 132, 255), 255);
        ui_text(x + 4, cy - 6, "VPN", UF_SMALL, 0xFFFFFF);
    }
    return x;
}
/* ---- Aurora's root phase (aurora_netstatus.h) ----
 * The note tells the kernel (credentials.c credentials_init_privdrop) that this init drops privileges itself, so it may
 * start as root; an init without it keeps the desktop user's identity. */
__asm__(".pushsection .note.nexus.init,\"a\",@note\n.balign 4\n.long 8\n.long 14\n.long 0x4e580001\n"
        ".asciz \"NexusOS\"\n.balign 4\n.asciz \"init-privdrop\"\n.balign 4\n.popsection\n");
static bool root_phase_done;
/* The root services' lifeline: pid 1 keeps the write end (close-on-exec, so no app inherits it); the services get the
 * read end as NEXUS_LIFELINE_FD and stop on end-of-file. The desktop user cannot signal root processes, so Shut Down
 * ends them by closing it (aurora_netstatus_shutdown). */
static int lifeline[2] = {-1, -1};
static pid_t spawn_service(const char* path, const char* name) {
    pid_t pid = fork();
    if (!pid) {
        sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL); signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL);
        if (lifeline[0] >= 0 && !fcntl(lifeline[0], F_SETFD, 0)) { char fd[16]; snprintf(fd, sizeof(fd), "%d", lifeline[0]); setenv("NEXUS_LIFELINE_FD", fd, 1); }
        execl(path, name, (char*)NULL); _exit(127);
    }
    return pid;
}
void aurora_netstatus_shutdown(void) {
    if (lifeline[1] < 0) return;
    close(lifeline[1]); lifeline[1] = -1;
    puts("[64] AURORA PRIVSEP root services asked to stop"); fflush(stdout);
}
static bool socket_up(const char* path, int tenths) {
    for (int i = 0; i < tenths; i++) { struct stat st; if (!stat(path, &st) && S_ISSOCK(st.st_mode)) return true; usleep(100000); }
    return false;
}
void aurora_netstatus_privsep(void) {
    if (getpid() != 1 || geteuid() != 0) return;
    root_phase_done = true;
    struct statfs fs; bool fat_root = !statfs("/", &fs) && fs.f_type == 0x4d44;   /* MSDOS_SUPER_MAGIC: no nexusd as root here */
    pid_t polkitd = -1, netd = -1, diskd = -1;
    mkdir("/var", 0755); mkdir("/var/lib", 0755); mkdir("/var/lib/nexus", 0700);   /* system state (the kernel's random seed, netd) */
    if (pipe2(lifeline, O_CLOEXEC)) lifeline[0] = lifeline[1] = -1;
    if (fat_root && !access("/usr/libexec/nexus-polkitd", X_OK)) { polkitd = spawn_service("/usr/libexec/nexus-polkitd", "nexus-polkitd"); socket_up("/run/nexus-polkit.sock", 30); }
    /* desk3b: the root disk service (mounts, formats, ejects for the session: it owns no block device); ext4: nexusd's unit */
    if (fat_root && !access("/usr/libexec/nexus-diskd", X_OK)) { diskd = spawn_service("/usr/libexec/nexus-diskd", "nexus-diskd"); socket_up("/run/nexus-diskd.sock", 30);
        printf("[64] AURORA PRIVSEP nexus-diskd pid=%ld\n", (long)diskd); fflush(stdout); }
    if (!access("/usr/libexec/nexus-netd", X_OK)) { netd = spawn_service("/usr/libexec/nexus-netd", "nexus-netd"); socket_up("/run/nexus-netd.sock", 50); }
    else if (!access("/bin/aurora-app", X_OK)) {   /* a disk without the service: the boot step once, as root, before the drop */
        pid_t apply = fork();
        if (!apply) { execl("/bin/aurora-app", "aurora-app", "network", "--apply", (char*)NULL); _exit(127); }
        if (apply > 0) { int st; while (waitpid(apply, &st, 0) < 0 && errno == EINTR) {} }
    }
    if (lifeline[0] >= 0) { close(lifeline[0]); lifeline[0] = -1; }
    if (lifeline[1] >= 0 && polkitd <= 0 && netd <= 0 && diskd <= 0) { close(lifeline[1]); lifeline[1] = -1; }
    if (!access("/nexus/init-as-root", F_OK)) { puts("[64] AURORA PRIVSEP keeps root (test disk /nexus/init-as-root)"); fflush(stdout); return; }
    if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000) || getuid() != 1000 || geteuid() != 1000 || getegid() != 1000 ||
        !setresuid(0, 0, 0)) {
        perror("[64] AURORA PRIVSEP cannot drop root"); fflush(stdout); exit(1);   /* never run the desktop as root */
    }
    struct { uint32_t version; int pid; } header = {0x20080522, 0}; struct { uint32_t effective, permitted, inheritable; } caps[2];   /* capget, v3 */
    bool none = !syscall(SYS_capget, &header, caps) && !(caps[0].effective | caps[1].effective | caps[0].permitted | caps[1].permitted);
    printf("[64] AURORA PRIVSEP root services started (nexus-netd pid=%ld, nexus-polkitd pid=%ld); desktop runs as uid=%d gid=%d CapEff=%s\n",
           (long)netd, (long)polkitd, (int)getuid(), (int)getgid(), none ? "0000000000000000" : "NOT-EMPTY");
    fflush(stdout);
    if (!none) { puts("[64] AURORA PRIVSEP capabilities left: refusing to run"); fflush(stdout); exit(1); }
}
/* One boot-time run of the saved network settings (fire and forget; the desktop reaps it). nexus-netd (started in the
 * root phase) applies them itself; only a desktop that never was root runs the old session step. */
void aurora_netstatus_boot(struct wl_event_loop* loop) {
    sampler_start(loop);
    if (root_phase_done || getenv("NEXUS_EXTERNAL_NETWORK")) return;   /* (a Linux guest manages its own DHCP lease) */
    if (access("/bin/aurora-app", X_OK)) return;
    pid_t child = fork();
    if (!child) { execl("/bin/aurora-app", "aurora-app", "network", "--apply", (char*)NULL); _exit(127); }
    if (child > 0) { printf("[64] AURORA NETWORK APPLY pid=%ld\n", (long)child); fflush(stdout); }
}
