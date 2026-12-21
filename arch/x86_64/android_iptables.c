/* iptables-restore and ip6tables-restore for Android on NexusOS.
 *
 * The kernel has no netfilter, so there are no iptables tables for Android's firewall rules (data saver, per-app
 * network restrictions, tethering NAT). The real iptables-restore fails on the first line ("*filter") and exits;
 * netd starts it again for every batch and logs each failure. That cost about 14 s of every Android boot
 * ("Creating child chains: 8449970us" and the hook setup after it).
 *
 * This program speaks netd's protocol (IptablesRestoreController): netd starts it with -v and writes a batch of
 * commands, then the comment "#PING"; iptables-restore -v echoes comment lines to stdout, so "#PING" coming back
 * means everything before it is done. Every batch is accepted and nothing is applied, which leaves the firewall
 * empty, as before, without the restarts. Listing commands (-S) get no rules back.
 *
 * Built static (musl, build.py). tests/android_image.py patch() puts it at /system/bin/iptables-restore and
 * /system/bin/ip6tables-restore, the Android disk included (android_disk.py create/update). */
#include <string.h>
#include <unistd.h>

int main(void) {
    static char buffer[1 << 16];
    size_t have = 0;
    for (;;) {
        ssize_t n = read(0, buffer + have, sizeof(buffer) - 1 - have);
        if (n <= 0) return 0;                                  /* netd closed the pipe: done */
        have += (size_t)n;
        char* start = buffer;
        for (char* end; (end = memchr(start, '\n', have - (size_t)(start - buffer))); start = end + 1) {
            size_t length = (size_t)(end - start) + 1;            /* the line with its newline */
            if (start[0] == '#' && write(1, start, length) != (ssize_t)length) return 1;   /* comments echoed, as -v does */
        }
        have -= (size_t)(start - buffer);
        memmove(buffer, start, have);
        if (have == sizeof(buffer) - 1) have = 0;              /* one line longer than the buffer: dropped */
    }
}
