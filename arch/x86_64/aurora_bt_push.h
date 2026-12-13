/* Bluetooth Classic Object Push client used by aurora_bluetooth.c.
 * SDP ServiceSearchAttribute on PSM 1, then OBEX 1.0 over RFCOMM.
 * No file name or body goes out before the secured RFCOMM connection.
 * Frame references and supported subset are in docs/MT7922_FIRMWARE.md. */
#ifndef AURORA_BT_PUSH_H
#define AURORA_BT_PUSH_H
#ifndef BT_PAGE_TEST
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#endif
enum { PUSH_IDLE, PUSH_PICK, PUSH_SDP, PUSH_CONNECT, PUSH_PUT, PUSH_LAST, PUSH_CLOSE };
enum { PUSH_MAX_FILES = 128, PUSH_NAME = 96, PUSH_MTU = 4096 };
struct push_file {
    char name[PUSH_NAME];
    uint64_t device, inode;
    uint32_t length;
};
struct push_state {
    int stage, stream, source, directory;
    uint8_t local[6], remote[6];
    struct push_file files[PUSH_MAX_FILES];
    int count, first, chosen;
    uint8_t tx[PUSH_MTU], rx[PUSH_MTU], attrs[4096], connection_id[5];
    unsigned tx_size, tx_sent, rx_size, mtu, connection_size;
    unsigned query, attrs_size, sent, offered;
    uint64_t due;
    bool connecting;
};
static struct push_state push = {.source = -1, .stream = -1, .directory = -1};
static void push_end(const char* message, bool error) {
    if (push.stream >= 0) close(push.stream);
    if (push.source >= 0) close(push.source);
    if (push.directory >= 0) close(push.directory);
    memset(&push, 0, sizeof(push));
    push.source = push.stream = push.directory = -1;
    if (message) note(message, error);
}
static unsigned push_be16(const uint8_t* b) { return (unsigned)b[0] << 8 | b[1]; }
static void push_put16(uint8_t* b, unsigned value) { b[0] = (uint8_t)(value >> 8); b[1] = (uint8_t)value; }

/* Only decode the nested sequences and fixed-size values used by the
 * ProtocolDescriptorList. Bound each element by its immediate parent. */
struct push_seq { const uint8_t* p; unsigned n; };
static bool push_sequence(struct push_seq* parent, struct push_seq* child) {
    if (parent->n < 2 || parent->p[0] < 0x35 || parent->p[0] > 0x37) return false;
    unsigned bytes = 1U << (parent->p[0] - 0x35);
    if (parent->n <= bytes) return false;
    unsigned n = 0;
    for (unsigned i = 1; i <= bytes; i++) n = (n << 8) | parent->p[i];
    if (n > parent->n - bytes - 1) return false;
    *child = (struct push_seq){parent->p + 1 + bytes, n};
    parent->p += 1 + bytes + n;
    parent->n -= 1 + bytes + n;
    return true;
}
static unsigned push_channel(const uint8_t* data, unsigned n) {
    struct push_seq root = {data,n}, records, record, list, protocol;
    if (!push_sequence(&root, &records) || root.n) return 0;
    while (push_sequence(&records, &record)) {
        if (record.n < 3 || memcmp(record.p, "\x09\x00\x04", 3)) continue;
        record.p += 3; record.n -= 3;
        if (!push_sequence(&record, &list) || record.n) continue;
        if (!push_sequence(&list, &protocol) || protocol.n < 3 || memcmp(protocol.p, "\x19\x01\x00", 3)) continue;
        if (!push_sequence(&list, &protocol) || protocol.n != 5 || memcmp(protocol.p, "\x19\x00\x03\x08", 4)) continue;
        unsigned ch = protocol.p[4];
        if (ch < 1 || ch > 30) continue;
        if (push_sequence(&list, &protocol) && protocol.n == 3 && !memcmp(protocol.p, "\x19\x00\x08", 3) && !list.n) return ch;
    }
    return 0;
}
static void push_packet(int stage, unsigned n) {
    push.stage = stage;
    push.tx_size = n;
    push.rx_size = push.tx_sent = 0;
    push.due = now + (stage == PUSH_CLOSE ? 2000 : 60000);
}
static void push_search(const uint8_t* continuation, unsigned count) {
    /* UUID 0x1105, max 512 bytes, attribute 0x0004. */
    const uint8_t request[] = {6,0,0,0,0, 0x35,3,0x19,0x11,5, 2,0, 0x35,3,9,0,4};
    memcpy(push.tx, request, sizeof(request));
    push_put16(push.tx + 1, ++push.query);
    push_put16(push.tx + 3, 13 + count);
    push.tx[17] = (uint8_t)count;
    if (count) memcpy(push.tx + 18, continuation, count);
    push_packet(PUSH_SDP, 18 + count);
}
static bool push_socket(unsigned channel) {
    /* sockaddr_rc and sockaddr_l2 on NexusOS use Linux layouts. */
    uint8_t src[14] = {31}, dst[14] = {31};
    int length = channel ? 10 : 14;
    memcpy(src + (channel ? 2 : 4), push.local, 6);
    memcpy(dst + (channel ? 2 : 4), push.remote, 6);
    if (channel) dst[8] = (uint8_t)channel;
    else dst[2] = 1;
    push.stream = socket(31, (channel ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_NONBLOCK | SOCK_CLOEXEC, channel ? 3 : 0);
    if (push.stream < 0 || bind(push.stream, (struct sockaddr*)src, length)) return false;
    if (channel) {
        /* BT_SECURITY_HIGH. Reject an unauthenticated pairing. */
        const uint8_t security[2] = {3,0};
        if (setsockopt(push.stream, 274, 4, security, sizeof(security))) return false;
    }
    push.connecting = connect(push.stream, (struct sockaddr*)dst, length) != 0;
    return !push.connecting || errno == EINPROGRESS;
}
static void push_sdp_reply(void) {
    const uint8_t* p = push.rx;
    unsigned n = push.rx_size;
    if (n < 8 || p[0] != 7 || push_be16(p + 1) != push.query || push_be16(p + 3) != n - 5) goto bad;
    unsigned fragment = push_be16(p + 5);
    if (fragment > n - 8 || fragment > 512 || fragment > sizeof(push.attrs) - push.attrs_size) goto bad;
    unsigned more = p[7 + fragment];
    if (more > 16 || n != 8 + fragment + more) goto bad;
    memcpy(push.attrs + push.attrs_size, p + 7, fragment);
    push.attrs_size += fragment;
    if (more) {
        if (!fragment || push.query >= 32) goto bad;
        push_search(p + 8 + fragment, more);
        return;
    }
    unsigned channel = push_channel(push.attrs, push.attrs_size);
    if (!channel) { push_end("No compatible Object Push service found.", true); return; }
    close(push.stream); push.stream = -1;
    if (!push_socket(channel)) { push_end("Could not open a secure Bluetooth connection.", true); return; }
    const uint8_t hello[] = {0x80,0,7,0x10,0, PUSH_MTU >> 8, 0};
    memcpy(push.tx, hello, sizeof(hello));
    push_packet(PUSH_CONNECT, sizeof(hello));
    note("Connecting to the file receiver...", false);
    return;
bad:
    push_end("Invalid Bluetooth service response.", true);
}
static bool push_headers(unsigned offset) {
    while (offset < push.rx_size) {
        unsigned left = push.rx_size - offset;
        const uint8_t* p = push.rx + offset;
        unsigned size;
        if (p[0] < 0x80) {
            if (left < 3 || (size = push_be16(p + 1)) < 3) return false;
        } else size = p[0] < 0xc0 ? 2 : 5;
        if (size > left) return false;
        if (p[0] == 0xcb && push.stage == PUSH_CONNECT) {
            if (push.connection_size) return false;
            memcpy(push.connection_id, p, 5); push.connection_size = 5;
        }
        offset += size;
    }
    return true;
}
static void push_next(void) {
    const struct push_file* f = &push.files[push.chosen];
    uint8_t* p = push.tx;
    memcpy(p + 3, push.connection_id, push.connection_size);
    unsigned at = 3 + push.connection_size;
    if (!push.sent) {
        /* Name is Unicode big-endian with a terminating zero. Only send
         * the reviewed basename, never a local directory or metadata. */
        unsigned n = (unsigned)strlen(f->name);
        p[at] = 1; push_put16(p + at + 1, 5 + 2*n); at += 3;
        for (unsigned i = 0; i <= n; i++) { p[at++] = 0; p[at++] = (uint8_t)f->name[i]; }
        p[at++] = 0xc3;
        push_put16(p + at, f->length >> 16); push_put16(p + at + 2, f->length); at += 4;
    }
    unsigned left = f->length - push.sent;
    unsigned take = push.mtu - at - 3;
    if (take > left) take = left;
    bool final = take == left;
    p[0] = final ? 0x82 : 2;
    p[at] = final ? 0x49 : 0x48;
    push_put16(p + at + 1, take + 3); at += 3;
    if (take && read(push.source, p + at, take) != (int)take) {
        push_end("Could not read the selected file.", true);
        return;
    }
    push_put16(p + 1, at + take);
    push.offered = take;
    push_packet(final ? PUSH_LAST : PUSH_PUT, at + take);
    snprintf(bt.message, sizeof(bt.message), "Sending file    %u%% acknowledged",
             f->length ? (unsigned)((uint64_t)push.sent * 100 / f->length) : 0);
}
static void push_reply(void) {
    bool hello = push.stage == PUSH_CONNECT;
    if (push.rx[0] != (push.stage == PUSH_PUT ? 0x90 : 0xa0)) {
        push_end("The receiver declined the transfer or returned an error.", true); return;
    }
    if ((hello && push.rx_size < 7) || !push_headers(hello ? 7 : 3)) {
        push_end("Invalid Object Push response.", true); return;
    }
    if (hello) {
        push.mtu = push_be16(push.rx + 5);
        if (push.mtu < 255 || push.rx[4] || (push.rx[3] >> 4) != 1) {
            push_end("Incompatible Object Push receiver.", true); return;
        }
        if (push.mtu > PUSH_MTU) push.mtu = PUSH_MTU;
    } else push.sent += push.offered;
    if (push.stage == PUSH_LAST) {
        /* Success is the peer's final PUT acknowledgement. Disconnect
         * is a best-effort courtesy, independent of that result. */
        push.tx[0] = 0x81;
        push_put16(push.tx + 1, 3 + push.connection_size);
        memcpy(push.tx + 3, push.connection_id, push.connection_size);
        push_packet(PUSH_CLOSE, 3 + push.connection_size);
    } else push_next();
}
static bool push_again(void) { return errno == EAGAIN || errno == EINTR; }
static bool push_tick(void) {
    if (push.stage < PUSH_SDP) return false;
    if (now >= push.due) {
        if (push.stage == PUSH_CLOSE) goto done;
        push_end("Bluetooth file transfer timed out.", true); return true;
    }
    if (push.connecting) {
        struct pollfd p = {push.stream, POLLOUT, 0};
        int result = poll(&p, 1, 0);
        if (!result || (result < 0 && errno == EINTR)) return false;
        int error = 0;
        socklen_t length = sizeof(error);
        if (result < 0 || !(p.revents & POLLOUT) || (p.revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            getsockopt(push.stream, SOL_SOCKET, SO_ERROR, &error, &length) || error) {
            push_end("Connection failed. Pair with a verified code and retry.", true); return true;
        }
        push.connecting = false;
    }
    if (push.tx_sent < push.tx_size) {
        unsigned left = push.tx_size - push.tx_sent;
        int n = (int)send(push.stream, push.tx + push.tx_sent, left, MSG_NOSIGNAL);
        if (n < 0 && push_again()) return false;
        if (n <= 0 || (push.stage == PUSH_SDP && n != (int)left)) goto lost;
        push.tx_sent += (unsigned)n;
        if (push.tx_sent < push.tx_size) return false;
    }
    if (push.stage == PUSH_CLOSE) goto done;
    if (push.stage == PUSH_SDP) {
        int n = (int)read(push.stream, push.rx, sizeof(push.rx));
        if (n < 0 && push_again()) return false;
        if (n <= 0) goto lost;
        push.rx_size = (unsigned)n;
        push_sdp_reply();
        return true;
    }
    for (unsigned part = 0; part < 2; part++) {
        unsigned goal = push.rx_size < 3 ? 3 : push_be16(push.rx + 1);
        if (goal < 3 || goal > sizeof(push.rx)) goto lost;
        if (push.rx_size < goal) {
            int n = (int)read(push.stream, push.rx + push.rx_size, goal - push.rx_size);
            if (n < 0 && push_again()) return false;
            if (n <= 0) goto lost;
            push.rx_size += (unsigned)n;
            if (push.rx_size < goal) return false;
        }
        if (push.rx_size == push_be16(push.rx + 1)) { push_reply(); return true; }
    }
    return false;
lost:
    if (push.stage != PUSH_CLOSE) {
        push_end("Bluetooth transfer interrupted. Delivery unconfirmed.", true); return true;
    }
done:
    push_end("File accepted by the receiver.", false); return true;
}

static bool push_name_ok(const char* name) {
    if (!name[0] || name[0] == '.' || strlen(name) >= PUSH_NAME) return false;
    for (; *name; name++) if ((unsigned char)*name < 32 || (unsigned char)*name > 126 ||
        *name == '/' || *name == '\\' || *name == ':') return false;
    return true;
}
static void push_pick(const uint8_t* local, const uint8_t* remote) {
    push_end(NULL, false);
    const char* home = getenv("HOME");
    if (!home || !*home) home = "/home/nexus";
    if (strncmp(home, "/home/", 6) || !push_name_ok(home + 6)) { note("No usable home directory.", true); return; }
    int user = open(home, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (user < 0) { note("Could not open the home directory.", true); return; }
    push.directory = openat(user, "Downloads", O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(user);
    if (push.directory < 0) { note("Could not open Downloads.", true); return; }
    int listing = dup(push.directory);
    DIR* dir = listing < 0 ? NULL : fdopendir(listing);
    if (!dir) {
        if (listing >= 0) close(listing);
        push_end("Could not read Downloads.", true); return;
    }
    struct dirent* entry;
    while (push.count < PUSH_MAX_FILES && (entry = readdir(dir))) {
        struct stat st;
        if (!push_name_ok(entry->d_name) ||
            fstatat(push.directory, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) ||
            !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > UINT32_MAX) continue;
        struct push_file* f = &push.files[push.count++];
        strcpy(f->name, entry->d_name);
        f->length = (uint32_t)st.st_size; f->device = st.st_dev; f->inode = st.st_ino;
    }
    closedir(dir);
    if (!push.count) { push_end("No eligible files found in Downloads.", true); return; }
    push.stage = PUSH_PICK;
    push.chosen = -1;
    memcpy(push.local, local, 6); memcpy(push.remote, remote, 6);
    note("Select one file, then verify the receiver address.", false);
}
static void push_start(void) {
    if (push.stage != PUSH_PICK || push.chosen < 0 || push.chosen >= push.count) return;
    struct push_file* f = &push.files[push.chosen];
    /* Keep the reviewed directory open. Reject a replacement, symlink,
     * device, pipe or resized file before opening any network socket. */
    struct stat st;
    push.source = openat(push.directory, f->name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (push.source < 0 || fstat(push.source, &st) || !S_ISREG(st.st_mode) ||
        st.st_dev != f->device || st.st_ino != f->inode || st.st_size != f->length) {
        push_end("File changed or unavailable. Select it again.", true); return;
    }
    close(push.directory); push.directory = -1;
    if (!push_socket(0)) { push_end("Could not connect to Bluetooth service discovery.", true); return; }
    push_search(NULL, 0);
    note("Checking for Object Push support...", false);
}
#endif
