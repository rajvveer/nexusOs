/* Native AF_UNIX streams/records/datagrams and descriptor/credential transfer.
 * SOCK_DGRAM (syslog's /dev/log, sd_notify, chronyc): a socket()-made datagram socket is connectionless; sendto/sendmsg
 * with an address (or the default destination of connect) queue one packet on the bound receiver (EPROTOTYPE for a
 * non-datagram receiver, ECONNREFUSED without one, at most UNIX_DGRAM_QLEN queued: EAGAIN or wait), recvfrom/recvmsg
 * return one datagram (MSG_TRUNC semantics) with the sender's address and SCM_CREDENTIALS when SO_PASSCRED is set.
 * socketpair(SOCK_DGRAM) ends are connected to each other and keep message boundaries like SOCK_SEQPACKET.
 * Every queue is bounded by its senders: a packet is charged to the socket that sent it (its bytes and PACKET_CHARGE) until
 * a receiver has taken it. A socket sends on while less than its SO_SNDBUF is charged to it; then it waits (SO_SNDTIMEO)
 * or gets EAGAIN, a stream write returns what it has sent so far, and POLLOUT follows the same test (send_room).
 * The pages of all queues are counted per user too (struct ipc_user): a user past his share of the memory is down to one
 * small message for each of his sockets, the others notice nothing. */
#include "native.h"
#include "../../kernel/string.h"

#define PAGE 4096
#define MAX_IOV 1024
#define MAX_RIGHTS 253
#define DONTWAIT 0x40ULL
#define NOSIGNAL 0x4000ULL
#define PEEK 2ULL
#define TRUNC 0x20U
#define CTRUNC 8U
uint64_t task_yields(void);   /* process.c: changes when the task slept */
struct control64 { uint64_t size; int32_t level, type; };
struct chunk { struct chunk* next; uint32_t used, room; uint8_t data[]; };
struct rights_owner { struct rights_owner* next; uint64_t count; uint32_t uid; };
static struct rights_owner* rights_owners;
struct unix_socket;
/* One page: the header, the descriptors, and behind them the first chunk of the data; what is longer goes on in further pages. */
struct packet {
    struct packet* next; struct chunk* data; uint64_t size, consumed;
    struct unix_socket* from;                      /* the sender, charged for the packet until packet_free */
    struct pid_identity* sender;
    struct rights_owner* owner;
    uint32_t credentials[3], pages;
    unsigned source_length; uint8_t source[109];   /* datagram sender's address */
    unsigned rights_count; struct open_file* rights[];
};
/* The descriptors of a message on its way into a packet. Each holds a reference of its own from the lookup on (another
 * thread can close its number at any time), which goes over to the packet. */
struct rights { unsigned count; struct open_file* files[MAX_RIGHTS]; };
#define UNIX_DGRAM_QLEN 512   /* Linux net.unix.max_dgram_qlen */
static int reserve_rights(unsigned count, struct rights_owner** owner) {
    if (!count) return 0;
    uint32_t uid = task_kernel_uid(); struct rights_owner* account;
    for (account = rights_owners; account && account->uid != uid; account = account->next) {}
    /* Linux checks the outstanding count before accepting another SCM batch. */
    if (account && account->count > task_resource_soft(7) &&
        !credentials_capable(credentials_current(), NULL, 24) && !credentials_capable(credentials_current(), NULL, 21)) return -109;
    if (!account) {
        account = kalloc(sizeof(*account)); if (!account) return -12;
        account->uid = uid; account->next = rights_owners; rights_owners = account;
    }
    account->count += count; *owner = account; return 0;
}
/* The packet's descriptors are no longer in flight: the caller releases them (the count is returned). */
static unsigned rights_landed(struct packet* packet) {
    unsigned count = packet->rights_count; struct rights_owner* account = packet->owner;
    packet->rights_count = 0; packet->owner = NULL; if (!account) return 0;
    if (account->count < count) panic("SCM_RIGHTS accounting underflow");
    account->count -= count;
    if (!account->count) {
        struct rights_owner** link = &rights_owners; while (*link && *link != account) link = &(*link)->next;
        if (!*link) panic("unowned SCM_RIGHTS account");
        *link = account->next; kfree(account, sizeof(*account));
    }
    return count;
}
static void rights_drop(struct rights* rights) { while (rights->count) fd_release(rights->files[--rights->count]); }   /* what no packet took over */
struct socket_pair;
struct ipc_user;
struct binding;
struct unix_address { unsigned length; uint8_t name[109]; };
enum socket_state { UNCONNECTED, LISTENING, CONNECTED };
struct unix_socket {
    struct socket_pair* pair; struct unix_socket* peer; unsigned type; enum socket_state state;
    bool closed, read_closed, write_closed, pass_credentials, have_peer_credentials, reuse_address;
    uint32_t peer_credentials[3], listen_credentials[3];
    struct pid_identity *peer_pid, *listen_pid; uint64_t peer_image;   /* the program that connected (space_image) */
    struct unix_address local_address, peer_address;
    struct binding* binding;
    struct unix_socket *pending_head, *pending_tail, *pending_next;
    unsigned pending_count, backlog;
    int error;
    uint64_t receive_timeout, send_timeout;   /* SO_RCVTIMEO (receives, accept) / SO_SNDTIMEO, ns; 0 = wait forever */
    struct packet *head, *tail;
    struct unix_socket* closing_next;
    unsigned queued; bool dgram_connected; struct unix_address dgram_peer;   /* unconnected SOCK_DGRAM */
    uint64_t sent; bool choked;   /* charged for its packets that nobody has taken yet; it was found full: somebody waits for room */
    uint64_t refused;             /* bytes of the record it was full for */
    struct unix_socket *squeezed_next, **squeezed_link;   /* in ipc_user.squeezed */
    bool binding_now;             /* a bind is creating the socket file (sleeps) */
    uint32_t option_buffer[2], option_lowat, option_flags;   /* SO_SNDBUF, SO_RCVBUF; kabi3: generic SOL_SOCKET options (kept) */
    void* bpf_filter;   /* abi3b: SO_ATTACH_BPF socket filter (ebpf.c), run on each message this socket receives */
};
void* ebpf_socket_prog(uint32_t fd, int* error);   /* ebpf.c (abi3b) */
void ebpf_socket_prog_put(void* prog);
uint64_t ebpf_socket_filter(void* prog, uint64_t length, int (*read)(void* cookie, uint64_t offset, void* out, unsigned size), void* cookie);
struct packet;
static int packet_read_bytes(void* cookie, uint64_t offset, void* out, unsigned size);
struct socket_pair { struct unix_socket ends[2]; struct ipc_user* user; unsigned changing, closing_count; };
/* What a queued packet costs its sender besides its bytes: the buffers of a small message, as Linux counts them (truesize). */
#define PACKET_CHARGE 768
#define SEND_MINIMUM 4608   /* Linux SOCK_MIN_SNDBUF */
#define MAX_PIECE 262144    /* of a stream write (SO_SNDBUFFORCE allows any limit) */
#define SEND_SMALL 1792     /* bytes that fit into the packet's own page beside MAX_RIGHTS descriptors */
#include "netdev.h"   /* sysctl_wmem_max, sysctl_rmem_max, sysctl_wmem_default, sysctl_rmem_default of the network namespace */
/* What one user's sockets have queued. The pages of a queue can neither be swapped out nor do they count for a process, and a
 * program can have any number of sockets, so SO_SNDBUF alone is no bound. The user is the one who made the socket, for a
 * connection the one who connected: what a service cannot deliver is its client's. */
struct ipc_user { struct ipc_user* next; uint64_t pairs, pages; struct unix_socket* squeezed; uint32_t uid; };
static struct ipc_user* ipc_users;
static uint64_t queued_pages;       /* of all users */
static unsigned squeezed_sockets;   /* of all users: found full because of the share */
/* A user's share is what all queues together leave of a quarter of the memory: an eighth for one user alone, less the more
 * others have, and always something for one who has nothing queued. */
static bool crowded(const struct ipc_user* user) { return user->pages + queued_pages > memory_total_pages() / 4; }
static void squeeze(struct unix_socket* socket) {
    if (socket->squeezed_link || socket->closed) return;
    struct unix_socket** head = &socket->pair->user->squeezed; socket->squeezed_next = *head; if (*head) (*head)->squeezed_link = &socket->squeezed_next;
    socket->squeezed_link = head; *head = socket; squeezed_sockets++;
}
static void unsqueeze(struct unix_socket* socket) {
    if (!socket->squeezed_link) return;
    *socket->squeezed_link = socket->squeezed_next; if (socket->squeezed_next) socket->squeezed_next->squeezed_link = socket->squeezed_link;
    socket->squeezed_link = NULL; socket->squeezed_next = NULL; squeezed_sockets--;
}
/* May the socket send a record of `size` bytes now (0: part of a stream)? The next message may reach over the limit, so one of
 * any allowed size always gets through. Past the user's share only an empty socket sends, and only what fits one page: each
 * of his sockets still works and costs about as much as the socket itself. */
static bool send_room(struct unix_socket* socket, uint64_t size) {
    bool crowd = crowded(socket->pair->user);
    if (crowd ? !socket->sent && size <= SEND_SMALL : socket->sent < socket->option_buffer[0]) { socket->refused = 0; return true; }
    socket->choked = true; socket->refused = size; if (crowd) squeeze(socket);
    return false;
}
/* Whoever waits for room goes on when a quarter of the limit is left in the queues (Linux unix_write_space); past the user's
 * share when nothing is left, or when the user is within it again (squeeze_end). */
static void send_space(struct unix_socket* socket) {
    if (!socket->choked || socket->closed) return;
    if (crowded(socket->pair->user)) { if (socket->sent) { squeeze(socket); return; } }
    else if (socket->sent * 4 > socket->option_buffer[0]) return;
    unsqueeze(socket); socket->choked = false; task_wake_channel(&socket->sent); event_source_changed(socket, 4);
}
/* Counted pages came free, which can bring any user below his share again. */
static void squeeze_end(void) {
    for (struct ipc_user* user = ipc_users; user; user = user->next)
        while (user->squeezed && !crowded(user)) { struct unix_socket* socket = user->squeezed; unsqueeze(socket); send_space(socket); }
}
struct binding { struct binding* next; struct unix_socket* socket; struct unix_address address; uint64_t inode; bool shadow; };
static struct binding* bindings;
static uint32_t autobind_sequence;
static unsigned live_pairs;
static struct unix_socket* closing;
static bool draining;
static void binding_remove(struct binding* binding) {
    struct binding** link = &bindings; while (*link && *link != binding) link = &(*link)->next;
    if (!*link) panic("unowned Unix socket name");
    *link = binding->next;
    if (binding->socket->binding == binding) binding->socket->binding = NULL;
    page_free((uint64_t)binding);
}
void ipc_path_unlinked(uint64_t inode) {
    for (struct binding* b = bindings; b;) {
        struct binding* next = b->next;
        if (b->address.length && b->address.name[0] && b->inode == inode) binding_remove(b);
        b = next;
    }
}
_Static_assert(sizeof(struct message64) == 56 && sizeof(struct packet) + MAX_RIGHTS * sizeof(void*) + sizeof(struct chunk) + SEND_SMALL <= PAGE && sizeof(struct socket_pair) <= PAGE, "IPC ABI/allocations");
unsigned ipc_live_pairs(void) { return live_pairs; }
bool ipc_rights_inflight(void) { return rights_owners != NULL; }
int ipc_socket_type(const struct unix_socket* socket) { return (int)socket->type; }
uint32_t ipc_ready(struct unix_socket* socket) {
    if (socket->state == LISTENING) return socket->pending_head ? 1 : 0;
    if (socket->type == 2 && socket->state == UNCONNECTED) return (send_room(socket, socket->refused) ? 4 : 0) | (socket->head || socket->read_closed ? 1 : 0) | (socket->error ? 8 : 0);
    if (socket->state == UNCONNECTED) return 4 | 16;
    struct unix_socket* peer = socket->peer;
    uint32_t ready = !peer || send_room(socket, socket->refused) ? 4 : 0;   /* kabi3: no POLLOUT while a send would wait */
    if (socket->head || socket->read_closed || !peer || peer->write_closed) ready |= 1;
    if (socket->read_closed || !peer || peer->write_closed) ready |= 0x2000;
    if (!peer || (socket->read_closed && socket->write_closed)) ready |= 16;
    if (socket->error) ready |= 8;
    return ready;
}
/* FIONREAD/SIOCINQ: queued bytes (stream/seqpacket) or the next datagram; Chrome's SyncSocket::Peek relies on it. */
int64_t ipc_available(struct unix_socket* socket) {
    if (socket->state == LISTENING) return -22;
    uint64_t total = 0;
    for (struct packet* p = socket->head; p; p = p->next) { total += p->size - p->consumed; if (socket->type == 2) break; }
    return total > 0x7FFFFFFF ? 0x7FFFFFFF : (int64_t)total;
}
static void pair_free(struct socket_pair* pair) {
    struct ipc_user* user = pair->user;
    if (!--user->pairs) {   /* a queued packet keeps its sender's pair, a closed socket is on no list */
        if (user->pages || user->squeezed) panic("Unix socket accounting");
        struct ipc_user** link = &ipc_users; while (*link != user) link = &(*link)->next;
        *link = user->next; kfree(user, sizeof(*user));
    }
    live_pairs--; page_free((uint64_t)pair);
}
static void reap(struct socket_pair* pair) {
    if (!pair->changing && !pair->closing_count && pair->ends[0].closed && pair->ends[1].closed) {
        for (unsigned i = 0; i < 2; i++) { pid_release(pair->ends[i].peer_pid); pid_release(pair->ends[i].listen_pid); }
        pair_free(pair);
    }
}
/* The packet has left its queue (or never reached one). Releasing its descriptors can sleep. */
static void packet_free(struct packet* packet) {
    for (struct chunk *chunk = packet->data->next, *next; chunk; chunk = next) { next = chunk->next; page_free((uint64_t)chunk); }
    struct unix_socket* from = packet->from; queued_pages -= packet->pages; from->pair->user->pages -= packet->pages;
    from->sent -= packet->size + PACKET_CHARGE; send_space(from); if (squeezed_sockets && packet->pages) squeeze_end();
    from->pair->changing--; reap(from->pair);
    unsigned rights = rights_landed(packet);
    for (unsigned i = 0; i < rights; i++) fd_release(packet->rights[i]);
    pid_release(packet->sender);
    page_free((uint64_t)packet);
}
void ipc_discard(struct unix_socket* socket) {
    struct socket_pair* pair = socket->pair; pair->changing++;
    struct unix_socket* pending = socket->pending_head;
    socket->pending_head = socket->pending_tail = NULL; socket->pending_count = 0;
    while (pending) { struct unix_socket* next = pending->pending_next; ipc_close(pending); pending = next; }
    struct packet* p = socket->head; socket->head = socket->tail = NULL; socket->queued = 0;
    while (p) { struct packet* next = p->next; packet_free(p); p = next; }
    pair->changing--; reap(pair);
}
void ipc_close(struct unix_socket* socket) {
    if (socket->closed) return;
    if (socket->binding) binding_remove(socket->binding);
    struct unix_socket* peer = socket->peer;
    if (peer) {
        if (socket->head) peer->error = 104;
        peer->peer = NULL; socket->peer = NULL;
        task_wake_channel(peer); task_wake_channel(&peer->sent); event_source_changed(peer, 0);
    }
    socket->closed = socket->read_closed = socket->write_closed = true; unsqueeze(socket);
    if (socket->bpf_filter) { ebpf_socket_prog_put(socket->bpf_filter); socket->bpf_filter = NULL; }   /* abi3b */
    task_wake_channel(socket); event_source_changed(socket, 0);
    socket->pair->closing_count++; socket->closing_next = closing; closing = socket;
    if (draining) return;
    draining = true;
    while (closing) {
        struct unix_socket* next = closing; closing = next->closing_next;
        struct socket_pair* pair = next->pair;
        ipc_discard(next); pair->closing_count--; reap(pair);
    }
    draining = false;
}
void ipc_mark(struct unix_socket* socket) {
    for (struct packet* p = socket->head; p; p = p->next)
        for (unsigned i = 0; i < p->rights_count; i++) fd_mark(p->rights[i]);
    for (struct unix_socket* child = socket->pending_head; child; child = child->pending_next)
        for (struct packet* p = child->head; p; p = p->next)
            for (unsigned i = 0; i < p->rights_count; i++) fd_mark(p->rights[i]);
}
static int vectors_load(const struct message64* message, struct iovec64* vectors, uint64_t* total) {
    if (message->count > MAX_IOV) return -90;   /* kabi3: UIO_MAXIOV: EMSGSIZE (Linux __copy_msghdr) */
    if (message->name && (int32_t)message->name_size < 0) return -22;   /* kabi3: a negative name length */
    if (message->count && !accessible(message->vectors, message->count * sizeof(*vectors), false)) return -14;
    if (message->count && copy_from_user(vectors, (void*)message->vectors, message->count * sizeof(*vectors))) return -14;
    *total = 0;
    for (uint64_t i = 0; i < message->count; i++) {
        if (vectors[i].size > 0x7FFFFFFFFFFFFFFFULL - *total) return -22;
        *total += vectors[i].size;
    }
    return 0;
}
/* the references taken here are the caller's, also after an error (rights_drop) */
static int controls_load(const struct message64* message, struct rights* rights) {
    if (message->control_size > 65536) return -105;
    if (message->control_size && !accessible(message->control, message->control_size, false)) return -14;
    uint64_t offset = 0;
    while (offset + sizeof(struct control64) <= message->control_size) {
        struct control64 control; copy_from_user(&control, (void*)(message->control + offset), sizeof(control));
        if (control.size < sizeof(control) || control.size > message->control_size - offset || control.level != 1) return -22;
        uint64_t bytes = control.size - sizeof(control);
        const void* data = (void*)(message->control + offset + sizeof(control));
        if (control.type == 1) {
            if ((bytes & 3) || bytes / 4 > MAX_RIGHTS - rights->count) return -22;
            for (uint64_t i = 0; i < bytes / 4; i++) {
                int fd; copy_from_user(&fd, (const uint8_t*)data + i * 4, 4);
                struct open_file* description = fd_lookup((uint64_t)(int64_t)fd); if (!description) return -9;
                if (iouring_descriptor(description)) return -22;   /* as Linux: a ring can hold the very socket it waits in, and neither would ever go */
                fd_reference(description); rights->files[rights->count++] = description;
            }
        } else if (control.type == 2) {
            if (bytes != 12) return -22;
            uint32_t credentials[3]; copy_from_user(credentials, data, sizeof(credentials));
            if (credentials[0] != task_visible_pid(task_pid()) || credentials[1] != task_uid() || credentials[2] != task_gid()) return -1;
        } else return -22;
        offset += (control.size + 7) & ~7ULL;
    }
    return 0;
}
static uint64_t deadline_after(uint64_t timeout) {
    if (!timeout) return 0;
    uint64_t now = native_clock_ns(); return timeout > ~0ULL - now ? ~0ULL : now + timeout;
}
/* a blocking wait bounded by SO_RCVTIMEO/SO_SNDTIMEO: expiry is EAGAIN, as Linux */
static int wait_bounded(void* channel, uint64_t deadline) {
    if (!deadline) return task_wait_channel(channel);
    int error = task_wait_until(channel, deadline); return error == -110 ? -11 : error;
}
static int broken_pipe(uint64_t flags) {
    if (!(flags & NOSIGNAL)) signals_enqueue(signals_current(), 13, 0, task_visible_pid(task_pid()), task_kernel_uid(), 0, false);
    return -32;
}
/* A packet with bytes [skip, skip + size) of the caller's buffers, which iov_access has found readable, and with the
 * descriptors that are left in `rights`; charged to the sender and, but for the one small message of a socket whose user is past
 * his share, to its user. Does not sleep, so what the caller has looked up stays valid. */
static int packet_build(struct unix_socket* from, const struct iovec64* vectors, uint64_t count, uint64_t skip, uint64_t size,
                        struct rights* rights, struct packet** result) {
    struct packet* packet = (void*)page_alloc(); if (!packet) return -12;
    unsigned files = rights ? rights->count : 0; struct ipc_user* user = from->pair->user;
    struct chunk* tail = packet->data = (void*)&packet->rights[files]; tail->room = (uint32_t)(PAGE - (uint64_t)(tail->data - (uint8_t*)packet));
    packet->size = size; if (!crowded(user)) { packet->pages = 1; user->pages++; queued_pages++; }
    packet->from = from; from->pair->changing++; from->sent += size + PACKET_CHARGE;
    packet->credentials[0] = task_pid(); packet->credentials[1] = task_kernel_uid();
    packet->sender = pid_lookup(task_pid(), pid_namespace_root()); pid_retain(packet->sender);
    packet->credentials[2] = credentials_kernel_id(credentials_current(), true, 0);
    int error = reserve_rights(files, &packet->owner); if (error) { packet_free(packet); return error; }
    if (files) { memcpy(packet->rights, rights->files, files * sizeof(*packet->rights)); packet->rights_count = files; rights->count = 0; }
    for (uint64_t i = 0; i < count && size; i++) {
        if (skip >= vectors[i].size) { skip -= vectors[i].size; continue; }
        uint64_t address = vectors[i].address + skip, part = vectors[i].size - skip; if (part > size) part = size;
        size -= part; skip = 0;
        while (part) {
            if (tail->used == tail->room) {
                struct chunk* next = (void*)page_alloc(); if (!next) { packet_free(packet); return -12; }
                next->room = PAGE - sizeof(*next); tail->next = next; tail = next; packet->pages++; user->pages++; queued_pages++;
            }
            uint64_t bytes = tail->room - tail->used; if (bytes > part) bytes = part;
            if (copy_from_user(tail->data + tail->used, (void*)address, bytes)) { packet_free(packet); return -14; }
            tail->used += (uint32_t)bytes; address += bytes; part -= bytes;
        }
    }
    *result = packet; return 0;
}
static void packet_queue(struct unix_socket* target, struct packet* packet) {
    if (target->tail) target->tail->next = packet; else target->head = packet;
    target->tail = packet; task_wake_channel(target); event_source_changed(target, 1);
}
/* abi3b: the program of SO_ATTACH_BPF on the receiving socket decides how much of a datagram or record arrives (Linux
 * sk_filter; not on streams). False: nothing, and the packet is gone. */
static bool packet_passes(struct unix_socket* target, struct packet* packet) {
    if (!target->bpf_filter || target->type == 1) return true;
    uint64_t keep = ebpf_socket_filter(target->bpf_filter, packet->size, packet_read_bytes, packet);
    if (!keep) { packet_free(packet); return false; }
    if (keep < packet->size) { packet->from->sent -= packet->size - keep; packet->size = keep; }   /* the sender is charged for the rest only */
    return true;
}
static int64_t send_vectors(struct unix_socket* socket, const struct iovec64* vectors, uint64_t count,
                            uint64_t total, struct rights* rights, uint64_t flags) {
    if (flags & 0x1ULL) return -95; /* Linux unix sockets reject only MSG_OOB; other send flags are ignored */
    if (socket->state != CONNECTED) return -107;
    bool stream = socket->type == 1; uint64_t done = 0, deadline = deadline_after(socket->send_timeout);
    for (;;) {   /* a stream write goes out in pieces of up to half the limit (Linux unix_stream_sendmsg), a record in one */
        struct unix_socket* peer = socket->peer; uint64_t yields = task_yields();   /* again after every wait: it may be gone */
        if (socket->write_closed || !peer || peer->read_closed) return done ? (int64_t)done : broken_pipe(flags);
        if (stream && !total) return 0;
        if (!stream && total > socket->option_buffer[0] - 32) return -90;
        if (!send_room(socket, stream ? 0 : total)) {
            int error = flags & DONTWAIT ? -11 : wait_bounded(&socket->sent, deadline); if (error) return done ? (int64_t)done : error;
            continue;
        }
        uint64_t piece = total - done, most = crowded(socket->pair->user) ? SEND_SMALL : socket->option_buffer[0] / 2 - 64; if (most > MAX_PIECE) most = MAX_PIECE;
        if (stream && piece > most) piece = most;
        if (!iov_access(vectors, (unsigned)count, done, piece, false)) return done ? (int64_t)done : -14;
        if (task_yields() != yields) continue;   /* see receive_vectors */
        struct packet* packet; int error = packet_build(socket, vectors, count, done, piece, rights, &packet);
        if (error) return done ? (int64_t)done : error;
        if (packet_passes(peer, packet)) packet_queue(peer, packet);
        done += piece;
        if (done == total) return (int64_t)done;
    }
}
static int packet_read_bytes(void* cookie, uint64_t offset, void* out, unsigned size) {   /* abi3b: LD_ABS/LD_IND of a socket filter */
    const struct packet* p = cookie; struct chunk* chunk = p->data; uint8_t* o = out;
    if (offset + size > p->size) return -1;
    while (chunk && offset >= chunk->used) { offset -= chunk->used; chunk = chunk->next; }
    while (size && chunk) {
        uint64_t part = chunk->used - offset; if (part > size) part = size;
        memcpy(o, chunk->data + offset, part); o += part; size -= (unsigned)part; offset = 0; chunk = chunk->next;
    }
    return size ? -1 : 0;
}
static void packet_copy(const struct packet* p, uint64_t offset, void* output, uint64_t size) {
    struct chunk* chunk = p->data;
    while (chunk && offset >= chunk->used) { offset -= chunk->used; chunk = chunk->next; }
    uint8_t* out = output;
    while (size && chunk) {
        uint64_t part = chunk->used - offset; if (part > size) part = size;
        copy_to_user(out, chunk->data + offset, part); out += part; size -= part; offset = 0; chunk = chunk->next;
    }
}
/* Where a receive call leaves what it learns besides the data: the caller's msghdr (recvmsg) or address and length (recvfrom). */
struct reply { struct message64 message; uint64_t header, name, name_length; uint32_t name_room; };
/* May everything the reply writes be written? Asked before a packet is touched: a page that is missing (or has to come
 * from the disk before the call runs again) then costs no data and no descriptors. */
static bool reply_writable(const struct reply* out, const struct unix_socket* socket, const struct packet* packet) {
    uint64_t controls = (packet && socket->pass_credentials ? 32 : 0) + (packet && packet->rights_count ? (16ULL + packet->rights_count * 4 + 7) & ~7ULL : 0);
    if (controls > out->message.control_size) controls = out->message.control_size;
    uint64_t name = packet && out->name ? packet->source_length + 2 : 0; if (name > out->name_room) name = out->name_room;
    return (!controls || accessible(out->message.control, controls, true)) && (!name || accessible(out->name, name, true)) &&
           (!out->name_length || accessible(out->name_length, 4, true)) && (!out->header || accessible(out->header, sizeof(out->message), true));
}
static void reply_write(struct reply* out, const struct packet* packet) {
    if (packet && out->name) {
        uint8_t address[2 + sizeof(packet->source)] = {1, 0}; uint32_t actual = packet->source_length + 2;
        memcpy(address + 2, packet->source, packet->source_length);
        copy_to_user((void*)out->name, address, actual < out->name_room ? actual : out->name_room); out->message.name_size = actual;
    }
    if (out->name_length) uput32(out->name_length, out->message.name_size);
    if (out->header) copy_to_user((void*)out->header, &out->message, sizeof(out->message));
}
static int64_t reply_empty(struct reply* out, const struct unix_socket* socket) {   /* the end of the stream, or no room asked for */
    out->message.control_size = 0; if (!reply_writable(out, socket, NULL)) return -14;
    reply_write(out, NULL); return 0;
}
/* into a control buffer that reply_writable has looked at */
static void controls_write(struct unix_socket* socket, const struct packet* packet, struct message64* message, uint64_t flags) {
    uint64_t capacity = message->control_size, written = 0;
    if (socket->pass_credentials) {
        if (capacity >= 32) {
            struct control64 c = {28, 1, 2};
            copy_to_user((void*)message->control, &c, sizeof(c));
            uint32_t credentials[3] = {pid_number(packet->sender, task_pid_namespace()), credentials_visible_id(packet->credentials[1], false), credentials_visible_id(packet->credentials[2], true)};
            copy_to_user((void*)(message->control + sizeof(c)), credentials, sizeof(credentials));
            clear_user(message->control + 28, 4); written = 32;
        } else message->flags |= CTRUNC;
    }
    if (packet->rights_count) {
        uint64_t available = capacity - written;
        uint64_t room = available >= 24 ? (available - 16) / 4 : 0;
        unsigned count = room < packet->rights_count ? (unsigned)room : packet->rights_count;
        if (count > packet->rights_count) count = packet->rights_count;
        while (count && ((16ULL + count * 4 + 7) & ~7ULL) > available) count--;
        unsigned installed = 0;
        for (; installed < count; installed++) {
            int fd = fd_install(packet->rights[installed], 0, (flags & 0x40000000ULL) != 0);
            if (fd < 0) break;
            copy_to_user((void*)(message->control + written + 16 + installed * 4), &fd, 4);
        }
        if (installed) {
            struct control64 c = {16ULL + installed * 4, 1, 1};
            copy_to_user((void*)(message->control + written), &c, sizeof(c));
            uint64_t aligned = (c.size + 7) & ~7ULL;
            clear_user(message->control + written + c.size, aligned - c.size); written += aligned;
        }
        if (installed < packet->rights_count) message->flags |= CTRUNC;
    }
    message->control_size = written;
}
static void vectors_fill(const struct iovec64* vectors, uint64_t count, uint64_t skip, struct packet* packet, uint64_t from, uint64_t length) {
    for (uint64_t i = 0; i < count && length; i++) {
        if (skip >= vectors[i].size) { skip -= vectors[i].size; continue; }
        uint64_t size = vectors[i].size - skip < length ? vectors[i].size - skip : length;
        packet_copy(packet, from, (void*)(vectors[i].address + skip), size);
        from += size; length -= size; skip = 0;
    }
}
/* A stream packet that stays queued after its first bytes are read: its descriptors go now. Releasing them can sleep, and
 * another reader may take the rest of the packet meanwhile, so they come off it first. */
static __attribute__((noinline)) void rights_detach(struct packet* packet) {
    struct open_file* files[MAX_RIGHTS]; unsigned count = packet->rights_count;
    memcpy(files, packet->rights, count * sizeof(*files)); rights_landed(packet);
    for (unsigned i = 0; i < count; i++) fd_release(files[i]);
}
static int64_t receive_vectors(struct unix_socket* socket, const struct iovec64* vectors, uint64_t count,
                               uint64_t capacity, struct reply* out, uint64_t flags) {
    if (flags & 0x1ULL) return -95;   /* Linux unix_stream_recvmsg rejects only MSG_OOB; other flags are ignored */
    /* MSG_WAITALL on a stream (Android init's property protocol): packets until the buffers are full, the stream
     * ends, an error or a signal; a later packet that carries descriptors ends the call before it (its rights stay) */
    bool waitall = socket->type == 1 && (flags & 0x100) && !(flags & PEEK);
    out->message.flags = 0; out->message.name_size = 0;
    if (socket->state != CONNECTED) return socket->type == 1 ? -22 : -107;   /* abi3b: SOCK_STREAM EINVAL (Linux unix_stream_read_generic; LTP splice07), SEQPACKET ENOTCONN */
    uint64_t total = 0, deadline = deadline_after(socket->receive_timeout);
    for (;;) {
        for (;;) {
            struct unix_socket* peer = socket->peer;
            if (!socket->head && socket->error) {
                if (total) return (int64_t)total;
                int error = socket->error; socket->error = 0; event_source_changed(socket, 0); return -error;
            }
            if (socket->read_closed || (!socket->head && (!peer || peer->write_closed))) return total ? (int64_t)total : reply_empty(out, socket);
            if (!capacity && socket->type == 1) return reply_empty(out, socket);
            if (socket->head) break;
            if (flags & DONTWAIT) return total ? (int64_t)total : -11;
            int error = wait_bounded(socket, deadline); if (error) return total ? (int64_t)total : error;
        }
        struct packet* packet = socket->head; uint64_t yields = task_yields();
        if (total && packet->rights_count) return (int64_t)total;
        uint64_t remaining = packet->size - packet->consumed, room = capacity - total;
        uint64_t wanted = room < remaining ? room : remaining;
        if (!iov_access(vectors, (unsigned)count, total, wanted, true) || (!total && !reply_writable(out, socket, packet))) return total ? (int64_t)total : -14;
        /* A page of the caller's that had to come from the disk may have waited for the task that was using the disk, and
         * that task may have run on into this queue: choose again. From here on nothing sleeps until the packet is out. */
        if (task_yields() != yields) continue;
        vectors_fill(vectors, count, total, packet, packet->consumed, wanted);
        if (socket->type != 1 && wanted < remaining) out->message.flags |= TRUNC;
        if (!total) { controls_write(socket, packet, &out->message, flags); reply_write(out, packet); }
        if (!(flags & PEEK)) {
            if (socket->type != 1 || wanted == remaining) {
                socket->head = packet->next; if (!socket->head) socket->tail = NULL;
                packet_free(packet);
            } else {
                packet->consumed += wanted;
                if (packet->rights_count) rights_detach(packet);
            }
        }
        event_source_changed(socket, 0);
        total += wanted;
        if (!waitall || total == capacity) return socket->type != 1 && (flags & TRUNC) ? (int64_t)remaining : (int64_t)total;
    }
}
/* ---- connectionless SOCK_DGRAM ---- */
static struct binding* abstract_binding(const struct unix_address* address);
static struct unix_socket* dgram_target(const struct unix_address* address, int* error) {
    struct binding* binding = NULL; *error = 0;
    if (!address->length) { *error = -22; return NULL; }
    if (!address->name[0]) binding = abstract_binding(address);
    else {
        uint64_t inode; *error = unix_path_inode((const char*)address->name, false, &inode); if (*error) return NULL;
        for (struct binding* b = bindings; b; b = b->next) if (b->address.name[0] && b->inode == inode) { binding = b; break; }
    }
    if (!binding || binding->socket->closed || binding->socket->read_closed) { *error = -111; return NULL; }
    if (binding->socket->type != 2) { *error = -91; return NULL; }
    return binding->socket;
}
static int64_t dgram_send(struct unix_socket* socket, const struct unix_address* to, const struct iovec64* vectors, uint64_t count,
                          uint64_t total, struct rights* rights, uint64_t flags) {
    if (flags & 0x1ULL) return -95;
    if (!to) { if (!socket->dgram_connected) return -107; to = &socket->dgram_peer; }
    struct unix_address target_address = *to; int error;
    struct unix_socket* target; uint64_t deadline = deadline_after(socket->send_timeout);
    for (;;) {   /* the target is looked up again after every wait: it may have closed meanwhile */
        if (socket->write_closed) return broken_pipe(flags);
        if (total > socket->option_buffer[0] - 32) return -90;                  /* EMSGSIZE: larger than the socket buffer */
        target = dgram_target(&target_address, &error); if (!target) return error;
        uint64_t yields = task_yields();
        void* full = !send_room(socket, total) ? (void*)&socket->sent : target->queued >= UNIX_DGRAM_QLEN ? (void*)target : NULL;
        if (full) { if ((error = flags & DONTWAIT ? -11 : wait_bounded(full, deadline))) return error; continue; }
        if (!iov_access(vectors, (unsigned)count, 0, total, false)) return -14;
        if (task_yields() == yields) break;   /* see receive_vectors */
    }
    struct packet* packet;   /* nothing sleeps from here on: the target stays */
    if ((error = packet_build(socket, vectors, count, 0, total, rights, &packet))) return error;
    packet->source_length = socket->local_address.length; memcpy(packet->source, socket->local_address.name, socket->local_address.length);
    if (packet_passes(target, packet)) { target->queued++; packet_queue(target, packet); }
    return (int64_t)total;
}
/* one datagram from the socket's own queue, with the sender's address */
static int64_t dgram_receive(struct unix_socket* socket, const struct iovec64* vectors, uint64_t count, uint64_t capacity,
                             struct reply* out, uint64_t flags) {
    if (flags & 0x1ULL) return -95;   /* Linux unix_dgram_recvmsg rejects only MSG_OOB */
    out->message.flags = 0; out->message.name_size = 0;
    uint64_t deadline = deadline_after(socket->receive_timeout), yields, size, wanted; struct packet* packet;
    do {   /* see receive_vectors */
        while (!(packet = socket->head)) {
            if (socket->error) { int error = socket->error; socket->error = 0; return -error; }
            if (socket->read_closed) return reply_empty(out, socket);
            if (flags & DONTWAIT) return -11;
            int error = wait_bounded(socket, deadline); if (error) return error;
        }
        yields = task_yields(); size = packet->size; wanted = capacity < size ? capacity : size;
        if (!iov_access(vectors, (unsigned)count, 0, wanted, true) || !reply_writable(out, socket, packet)) return -14;
    } while (task_yields() != yields);
    vectors_fill(vectors, count, 0, packet, 0, wanted);
    if (wanted < size) out->message.flags |= TRUNC;
    controls_write(socket, packet, &out->message, flags); reply_write(out, packet);
    if (!(flags & PEEK)) {
        socket->head = packet->next; if (!socket->head) socket->tail = NULL;
        if (socket->queued-- == UNIX_DGRAM_QLEN) task_wake_channel(socket);   /* senders wait for a place in the queue */
        packet_free(packet);
    }
    event_source_changed(socket, 0);
    return (flags & TRUNC) ? (int64_t)size : (int64_t)wanted;
}
static bool dgram_unconnected(const struct unix_socket* socket) { return socket->type == 2 && socket->state == UNCONNECTED; }
int64_t ipc_write(struct unix_socket* socket, uint64_t address, uint64_t count, uint64_t flags) {
    if (count > 0x7FFFFFFFFFFFFFFFULL) return -22;
    struct iovec64 vector = {address, count};
    return dgram_unconnected(socket) ? dgram_send(socket, NULL, &vector, 1, count, NULL, flags) : send_vectors(socket, &vector, 1, count, NULL, flags);
}
int64_t ipc_vectors(struct unix_socket* socket, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, uint64_t flags) {
    struct reply out = {0};
    if (dgram_unconnected(socket)) return write ? dgram_send(socket, NULL, vectors, count, total, NULL, flags) :
                                                  dgram_receive(socket, vectors, count, total, &out, flags);
    return write ? send_vectors(socket, vectors, count, total, NULL, flags) :
                   receive_vectors(socket, vectors, count, total, &out, flags);
}
int64_t ipc_read(struct unix_socket* socket, uint64_t address, uint64_t count, uint64_t flags) {
    struct iovec64 vector = {address, count};
    return ipc_vectors(socket, &vector, 1, count, false, flags);
}
static int socket_type(uint64_t domain, uint64_t type, uint64_t protocol) {
    if (domain != 1) return -97;
    if (protocol || (type & ~(0x80000ULL | 0x800ULL | 15ULL))) return -22;
    unsigned kind = type & 15; if (kind != 1 && kind != 2 && kind != 5) return -94;
    return kind;
}
static struct pid_identity* current_credentials(uint32_t credentials[3]) {
    credentials[0] = task_pid(); credentials[1] = credentials_kernel_id(credentials_current(), false, 1);
    credentials[2] = credentials_kernel_id(credentials_current(), true, 1);
    struct pid_identity* pid = pid_lookup(task_pid(), pid_namespace_root()); pid_retain(pid); return pid;
}
static struct socket_pair* pair_create(unsigned type) {
    uint32_t uid = task_kernel_uid(); struct ipc_user* user = ipc_users; while (user && user->uid != uid) user = user->next;
    struct socket_pair* pair = (void*)page_alloc(); if (!pair) return NULL;
    if (!user) {
        user = kalloc(sizeof(*user)); if (!user) { page_free((uint64_t)pair); return NULL; }
        user->uid = uid; user->next = ipc_users; ipc_users = user;
    }
    pair->user = user; user->pairs++; live_pairs++;
    for (unsigned i = 0; i < 2; i++) {
        struct unix_socket* end = &pair->ends[i]; end->pair = pair; end->type = type; end->closed = true;
        end->option_buffer[0] = sysctl_wmem_default < SEND_MINIMUM ? SEND_MINIMUM : (uint32_t)sysctl_wmem_default;
        end->option_buffer[1] = (uint32_t)sysctl_rmem_default;
    }
    return pair;
}
static int socket_create(uint64_t domain, uint64_t type, uint64_t protocol) {
    int kind = socket_type(domain, type, protocol); if (kind < 0) return kind;
    struct socket_pair* pair = pair_create(kind); if (!pair) return -12;
    pair->ends[0].closed = false;
    int fd = fd_create_socket(&pair->ends[0], type);
    if (fd < 0) pair_free(pair);
    return fd;
}
static int address_load(uint64_t pointer, uint64_t size, struct unix_address* address) {
    if (size < 2 || size > 110) return -22;
    if (!accessible(pointer, size, false)) return -14;
    uint16_t family; copy_from_user(&family, (void*)pointer, 2); if (family != 1) return -22;
    memset(address, 0, sizeof(*address)); address->length = size - 2;
    if (address->length) copy_from_user(address->name, (void*)(pointer + 2), address->length);
    if (address->length && address->name[0]) {
        unsigned length = 0; while (length < address->length && address->name[length]) length++;
        address->name[length] = 0; address->length = length + 1;
    }
    return 0;
}
static int address_output(uint64_t pointer, uint64_t size_pointer, const struct unix_address* address, bool copy) {
    if (!accessible(size_pointer, 4, true)) return -14;
    if ((int32_t)uget32(size_pointer) < 0) return -22;   /* kabi3: Linux move_addr_to_user */
    uint32_t actual = address->length + 2, amount = uget32(size_pointer); if (amount > actual) amount = actual;
    if (amount && !accessible(pointer, amount, true)) return -14;
    if (copy) {
        uint8_t result[111] = {1, 0}; memcpy(result + 2, address->name, address->length);
        if (amount) copy_to_user((void*)pointer, result, amount);
        uput32(size_pointer, actual);
    }
    return 0;
}
/* Abstract names belong to a network namespace. Android runs in the desktop's (task_net_shadowed), so its names and the
 * desktop's are kept apart here: its system user has the desktop user's number, all that many a listener asks for (X11). */
static struct binding* abstract_binding(const struct unix_address* address) {
    for (struct binding* b = bindings; b; b = b->next)
        if (!b->address.name[0] && b->shadow == task_net_shadowed() && b->address.length == address->length &&
            !memcmp(b->address.name, address->name, address->length)) return b;
    return NULL;
}
static int bind_address(struct unix_socket* socket, struct unix_address* address) {
    if (socket->state != UNCONNECTED || socket->local_address.length || socket->binding_now) return -22;
    if (!address->length) {
        address->length = 6; address->name[0] = 0;
        unsigned attempts = 0;
        do {
            uint32_t value = ++autobind_sequence & 0xFFFFF;
            for (unsigned i = 0; i < 5; i++) address->name[i + 1] = "0123456789abcdef"[(value >> ((4 - i) * 4)) & 15];
            if (++attempts > 0x100000) return -98;
        } while (abstract_binding(address));
    }
    if (!address->name[0] && abstract_binding(address)) return -98;
    struct binding* binding = (void*)page_alloc(); if (!binding) return -12;
    if (address->name[0]) {
        socket->binding_now = true;    /* creating the file can sleep: a second bind meanwhile would leave the first name behind */
        int error = unix_path_inode((const char*)address->name, true, &binding->inode);
        socket->binding_now = false;
        if (error) { page_free((uint64_t)binding); return error; }
    }
    binding->socket = socket; binding->address = *address; binding->shadow = task_net_shadowed(); binding->next = bindings; bindings = binding;
    socket->binding = binding; socket->local_address = *address; return 0;
}
static int socket_bind(struct unix_socket* socket, uint64_t pointer, uint64_t size) {
    struct unix_address address; int error = address_load(pointer, size, &address);
    return error ? error : bind_address(socket, &address);
}
static int socket_listen(struct unix_socket* socket, int backlog) {
    if (socket->state == CONNECTED || !socket->local_address.length) return -22;
    socket->backlog = backlog < 0 || backlog > 4096 ? 4096 : (unsigned)backlog;
    socket->state = LISTENING;
    pid_release(socket->listen_pid); socket->listen_pid = current_credentials(socket->listen_credentials);
    task_wake_channel(socket); event_source_changed(socket, 0); return 0;
}
static int socket_connect(struct unix_socket* socket, uint64_t pointer, uint64_t size, bool nonblock) {
    if (socket->state == CONNECTED) return -106;
    if (socket->state != UNCONNECTED) return -22;
    struct unix_address address; int error = address_load(pointer, size, &address); if (error) return error;
    if (!address.length) return -22;
    if (socket->pass_credentials && !socket->local_address.length) {
        struct unix_address local = {0}; error = bind_address(socket, &local); if (error) return error;
    }
    struct binding* binding = NULL;
    if (!address.name[0]) binding = abstract_binding(&address);
    else {
        uint64_t inode; error = unix_path_inode((const char*)address.name, false, &inode); if (error) return error;
        for (struct binding* b = bindings; b; b = b->next) if (b->address.name[0] && b->inode == inode) { binding = b; break; }
    }
    if (!binding) return -111;
    struct unix_socket* listener = binding->socket;
    if (listener->type != socket->type) return -91;
    struct socket_pair* held = listener->pair; held->changing++;
    uint64_t deadline = deadline_after(socket->send_timeout);
    for (;;) {
        if (socket->state != UNCONNECTED) { error = -106; break; }
        if (listener->closed || listener->state != LISTENING || listener->read_closed) { error = -111; break; }
        if (listener->pending_count <= listener->backlog) {
            struct socket_pair* pair = pair_create(socket->type); if (!pair) { error = -12; break; }
            struct unix_socket* child = &pair->ends[0]; child->closed = false; child->state = CONNECTED;
            child->peer = socket; socket->peer = child; socket->state = CONNECTED;
            child->local_address = listener->local_address; child->peer_address = socket->local_address;
            socket->peer_address = child->local_address; child->pass_credentials = listener->pass_credentials;
            child->reuse_address = listener->reuse_address;
            child->peer_pid = current_credentials(child->peer_credentials); child->have_peer_credentials = true; child->peer_image = space_image(space_current());
            memcpy(socket->peer_credentials, listener->listen_credentials, sizeof(socket->peer_credentials)); socket->have_peer_credentials = true;
            socket->peer_pid = listener->listen_pid; pid_retain(socket->peer_pid);
            if (listener->pending_tail) listener->pending_tail->pending_next = child; else listener->pending_head = child;
            listener->pending_tail = child; listener->pending_count++;
            task_wake_channel(listener); event_source_changed(listener, 1); event_source_changed(socket, 4); error = 0; break;
        }
        if (nonblock) { error = -11; break; }
        error = wait_bounded(listener, deadline); if (error) break;
    }
    held->changing--; reap(held); return error;
}
static int socket_accept(struct unix_socket* listener, uint64_t address, uint64_t size_pointer, uint64_t flags, bool nonblock) {
    if (flags & ~(0x80000ULL | 0x800ULL)) return -22;
    uint64_t deadline = deadline_after(listener->receive_timeout);
    for (;;) {
        if (listener->state != LISTENING || listener->read_closed) return -22;
        if (listener->pending_head) break;
        if (nonblock) return -11;
        int error = wait_bounded(listener, deadline); if (error) return error;
    }
    struct unix_socket* child = listener->pending_head;
    if (address) { int error = address_output(address, size_pointer, &child->peer_address, false); if (error) return error; }
    int fd = fd_create_socket(child, flags); if (fd < 0) return fd;
    listener->pending_head = child->pending_next; child->pending_next = NULL;
    if (!listener->pending_head) listener->pending_tail = NULL;
    listener->pending_count--; task_wake_channel(listener); event_source_changed(listener, 0);
    if (address) { int error = address_output(address, size_pointer, &child->peer_address, true); if (error) { fd_close(fd); return error; } }
    return fd;
}
static int socketpair_create(uint64_t domain, uint64_t type, uint64_t protocol, uint64_t address) {
    if ((type & ~(0x80000ULL | 0x800ULL | 15ULL)) || (type & 15) >= 11) return -22;   /* kabi3: Linux checks the type before the family */
    if (domain == 2 || domain == 10) {   /* kabi3: inet_create's protocol rules, then sock_no_socketpair (LTP socketpair01) */
        unsigned kind = type & 15; bool known;
        if (kind == 1) known = protocol == 0 || protocol == 6;
        else if (kind == 2) known = protocol == 0 || protocol == 17 || protocol == 136 || protocol == (domain == 2 ? 1ULL : 58ULL);
        else if (kind == 3) known = protocol && protocol < 256;
        else return -94;
        if (!known) return -93;
        bool net_raw_capable(void);   /* netlink.c */
        if (kind == 3 && !net_raw_capable()) return -1;
        return -95;
    }
    int kind = socket_type(domain, type, protocol); if (kind < 0) return kind;
    if (!accessible(address, 8, true)) return -14;
    struct socket_pair* pair = pair_create(kind); if (!pair) return -12;
    for (unsigned i = 0; i < 2; i++) {
        pair->ends[i].peer = &pair->ends[i ^ 1]; pair->ends[i].state = CONNECTED;
        pair->ends[i].peer_pid = current_credentials(pair->ends[i].peer_credentials); pair->ends[i].have_peer_credentials = true;
    }
    pair->ends[0].closed = false;
    int a = fd_create_socket(&pair->ends[0], type);
    if (a < 0) { pair->ends[0].closed = true; reap(pair); return a; }
    pair->ends[1].closed = false;
    int b = fd_create_socket(&pair->ends[1], type);
    if (b < 0) { pair->ends[1].closed = true; fd_close(a); return b; }
    int ends[2] = {a, b}; if (copy_to_user((void*)address, ends, sizeof(ends))) { fd_close(a); fd_close(b); return -14; } return 0;
}
static int socket_option(struct unix_socket* socket, struct registers* r, bool get) {
    if (r->rsi != 1) return -92;
    if (r->rdx == 20 || r->rdx == 21 || r->rdx == 66 || r->rdx == 67) {   /* SO_RCVTIMEO / SO_SNDTIMEO (old and new: a 64-bit timeval) */
        uint64_t* target = r->rdx == 21 || r->rdx == 67 ? &socket->send_timeout : &socket->receive_timeout;
        int64_t time[2];
        if (get) {
            if (!accessible(r->r8, 4, true)) return -14;
            uint32_t size = uget32(r->r8); if (size > 16) size = 16;
            time[0] = (int64_t)(*target / 1000000000ULL); time[1] = (int64_t)(*target % 1000000000ULL / 1000);
            if (size && !accessible(r->r10, size, true)) return -14;
            copy_to_user((void*)r->r10, time, size); uput32(r->r8, size); return 0;
        }
        if (r->r8 < 16) return -22;
        if (!accessible(r->r10, 16, false)) return -14;
        copy_from_user(time, (void*)r->r10, 16);
        if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000) return -33;
        uint64_t micros = (uint64_t)time[1] * 1000;
        if ((uint64_t)time[0] > (~0ULL - micros) / 1000000000ULL) return -22;
        *target = (uint64_t)time[0] * 1000000000ULL + micros; return 0;
    }
    if (!get && r->rdx != 16) {   /* kabi3: SOL_SOCKET options every Linux socket takes (sock_setsockopt) */
        if (r->r8 < 4) return -22;
        if (!accessible(r->r10, 4, false)) return -14;
        uint32_t v = uget32(r->r10);
        switch (r->rdx) {
        case 7: case 8: case 32: case 33:   /* SO_SNDBUF/SO_RCVBUF: at most net.core.wmem_max/rmem_max (not FORCE), stored doubled, at least 4608/2304 */
            if (r->rdx > 8 && !credentials_capable(credentials_current(), NULL, 12)) return -1;
            { bool receive = r->rdx == 8 || r->rdx == 33; uint32_t most = 0x7FFFFFFF / 2, minimum = receive ? 2304 : SEND_MINIMUM;
              if (r->rdx > 8 && v >> 31) v = 0;
              if (r->rdx <= 8 && (uint32_t)(receive ? sysctl_rmem_max : sysctl_wmem_max) < most) most = (uint32_t)(receive ? sysctl_rmem_max : sysctl_wmem_max);
              uint32_t doubled = (v > most ? most : v) * 2;
              socket->option_buffer[receive] = doubled < minimum ? minimum : doubled; if (!receive) send_space(socket); }
            return 0;
        case 18: socket->option_lowat = v ? v : 1; return 0;                     /* SO_RCVLOWAT */
        case 50: {   /* abi3b: SO_ATTACH_BPF (an eBPF socket filter program fd, ebpf.c) */
            int error; void* prog = ebpf_socket_prog(v, &error); if (!prog) return error;
            if (socket->bpf_filter) ebpf_socket_prog_put(socket->bpf_filter);
            socket->bpf_filter = prog; return 0;
        }
        case 27:     /* SO_DETACH_FILTER / SO_DETACH_BPF */
            if (!socket->bpf_filter) return -2;
            ebpf_socket_prog_put(socket->bpf_filter); socket->bpf_filter = NULL; return 0;
        case 2: case 9: case 12: case 34: case 6: case 5: case 15: case 47:   /* REUSEADDR KEEPALIVE PRIORITY PASSSEC BROADCAST DONTROUTE REUSEPORT BUSY_POLL */
            { unsigned bit = r->rdx == 2 ? 1 : r->rdx == 9 ? 2 : r->rdx == 34 ? 4 : r->rdx == 6 ? 8 : r->rdx == 5 ? 16 : r->rdx == 15 ? 32 : 0;
              if (r->rdx == 12 && v > 6 && !credentials_capable(credentials_current(), NULL, 12)) return -1;
              if (r->rdx == 2) socket->reuse_address = v != 0;   /* AF_UNIX names stay exclusive: Go sets it on every listener */
              if (bit) socket->option_flags = v ? socket->option_flags | bit : socket->option_flags & ~bit; }
            return 0;
        }
        return -92;
    }
    if (!get) {
        if (r->r8 < 4) return -22;
        if (!accessible(r->r10, 4, false)) return -14;
        socket->pass_credentials = uget32(r->r10) != 0;
        return 0;
    }
    if (!accessible(r->r8, 4, true)) return -14;
    uint32_t value[3] = {0}; uint32_t size = 4;
    switch (r->rdx) {
    case 2: value[0] = socket->reuse_address; break;
    case 3: value[0] = socket->type; break;
    case 4: value[0] = socket->error; break;
    case 16: value[0] = socket->pass_credentials; break;
    case 17:
        value[0] = socket->have_peer_credentials ? pid_number(socket->peer_pid, task_pid_namespace()) : 0;
        value[1] = socket->have_peer_credentials ? credentials_visible_id(socket->peer_credentials[1], false) : 0xFFFFFFFFU;
        value[2] = socket->have_peer_credentials ? credentials_visible_id(socket->peer_credentials[2], true) : 0xFFFFFFFFU;
        size = 12; break;
    case SO_NEXUS_PEER_IMAGE: value[0] = socket->peer_image && space_image(task_space(pid_number(socket->peer_pid, pid_namespace_root()))) == socket->peer_image; break;
    case 30: value[0] = socket->state == LISTENING; break;
    case 7: case 8: value[0] = socket->option_buffer[r->rdx == 8]; break;   /* SO_SNDBUF bounds what the socket has queued (send_room); SO_RCVBUF is only reported, as Linux */
    case 18: value[0] = socket->option_lowat ? socket->option_lowat : 1; break;
    case 9: value[0] = (socket->option_flags & 2) != 0; break;
    case 34: value[0] = (socket->option_flags & 4) != 0; break;
    case 6: value[0] = (socket->option_flags & 8) != 0; break;
    case 5: value[0] = (socket->option_flags & 16) != 0; break;
    case 15: value[0] = (socket->option_flags & 32) != 0; break;
    case 38: break;
    case 39: value[0] = 1; break;
    default: return -92;
    }
    { uint32_t capacity = uget32(r->r8); if (size > capacity) size = capacity; }
    if (size && !accessible(r->r10, size, true)) return -14;
    copy_to_user((void*)r->r10, value, size); uput32(r->r8, size);
    if (r->rdx == 4) { socket->error = 0; event_source_changed(socket, 0); }
    return 0;
}
int64_t ipc_socket_call(struct unix_socket* socket, uint64_t status_flags, struct registers* r) {
    uint64_t flags = r->rax == 46 || r->rax == 47 ? r->rdx : r->r10;
    if (status_flags & 0x800) flags |= DONTWAIT;
    if (r->rax == 49) return socket_bind(socket, r->rsi, r->rdx);
    if (r->rax == 50) return socket->type == 2 ? -95 : socket_listen(socket, (int32_t)r->rsi);
    if (r->rax == 42 && dgram_unconnected(socket)) {   /* datagram connect: the default destination (AF_UNSPEC dissolves it) */
        if (r->rdx >= 2 && accessible(r->rsi, 2, false) && uget16(r->rsi) == 0) { socket->dgram_connected = false; return 0; }
        struct unix_address address; int error = address_load(r->rsi, r->rdx, &address); if (error) return error;
        if (!dgram_target(&address, &error)) return error;
        socket->dgram_peer = address; socket->dgram_connected = true; return 0;
    }
    if (r->rax == 42) return socket_connect(socket, r->rsi, r->rdx, (status_flags & 0x800) != 0);
    if (r->rax == 43 || r->rax == 288) return socket_accept(socket, r->rsi, r->rdx, r->rax == 288 ? r->r10 : 0, (status_flags & 0x800) != 0);
    if (r->rax == 54 || r->rax == 55) return socket_option(socket, r, r->rax == 55);
    if (r->rax == 48) {
        if (r->rsi > 2) return -22;
        if (socket->state == UNCONNECTED) return -107;
        if (r->rsi != 1) socket->read_closed = true;
        if (r->rsi != 0) socket->write_closed = true;
        if (r->rsi != 1) ipc_discard(socket);   /* can sleep (the last reference of a queued descriptor) */
        for (unsigned i = 0; i < 2; i++) {
            struct unix_socket* end = i ? socket->peer : socket; if (!end) break;
            task_wake_channel(end); task_wake_channel(&end->sent); event_source_changed(end, 0);
        }
        return 0;
    }
    if (r->rax == 52 && dgram_unconnected(socket)) return socket->dgram_connected ? address_output(r->rsi, r->rdx, &socket->dgram_peer, true) : -107;
    if (r->rax == 51 || r->rax == 52) {
        if (r->rax == 52 && socket->state != CONNECTED) return -107;
        return address_output(r->rsi, r->rdx, r->rax == 51 ? &socket->local_address : &socket->peer_address, true);
    }
    if (r->rax == 44) {
        if (dgram_unconnected(socket) && r->r8) {
            struct unix_address to; int error = address_load(r->r8, r->r9, &to); if (error) return error;
            if (r->rdx > 0x7FFFFFFFFFFFFFFFULL) return -22;
            struct iovec64 vector = {r->rsi, r->rdx};
            return dgram_send(socket, &to, &vector, 1, r->rdx, NULL, flags);
        }
        if (r->r8 || r->r9) return socket->type == 2 ? -106 : -106;
        return ipc_write(socket, r->rsi, r->rdx, flags);
    }
    if (r->rax == 45) {
        if (dgram_unconnected(socket)) {
            struct iovec64 vector = {r->rsi, r->rdx}; struct reply out = {0};
            if (r->r8) {
                if (!accessible(r->r9, 4, true)) return -14;
                out.name = r->r8; out.name_length = r->r9; out.name_room = uget32(r->r9);
                if ((int32_t)out.name_room < 0) return -22;   /* kabi3: Linux move_addr_to_user */
            }
            return dgram_receive(socket, &vector, 1, r->rdx, &out, flags);
        }
        if (r->r8) {
            if (!accessible(r->r9, 4, true)) return -14;
            uput32(r->r9, 0);
        }
        return ipc_read(socket, r->rsi, r->rdx, flags);
    }
    if (!accessible(r->rsi, sizeof(struct message64), r->rax == 47)) return -14;
    struct message64 message; copy_from_user(&message, (void*)r->rsi, sizeof(message));
    struct iovec64 vectors[MAX_IOV]; uint64_t total;
    int error = vectors_load(&message, vectors, &total); if (error) return error;
    if (r->rax == 46) {
        struct unix_address to; bool named = dgram_unconnected(socket) && message.name;
        if (named) { error = address_load(message.name, message.name_size, &to); if (error) return error; }
        else if (message.name || message.name_size) return -106;
        struct rights rights; rights.count = 0;
        int64_t result = controls_load(&message, &rights);
        if (!result) result = dgram_unconnected(socket) ? dgram_send(socket, named ? &to : NULL, vectors, message.count, total, &rights, flags) :
                                                          send_vectors(socket, vectors, message.count, total, &rights, flags);
        rights_drop(&rights); return result;
    }
    struct reply out = {.message = message, .header = r->rsi};
    if (!dgram_unconnected(socket)) return receive_vectors(socket, vectors, message.count, total, &out, flags);
    out.name = message.name; out.name_room = message.name_size;
    return dgram_receive(socket, vectors, message.count, total, &out, flags);
}
int64_t ipc_call(struct registers* r) {
    if (r->rax == 41) return socket_create(r->rdi, r->rsi, r->rdx);
    if (r->rax == 53) return socketpair_create(r->rdi, r->rsi, r->rdx, r->r10);
    struct open_file* description = fd_lookup(r->rdi); if (!description) return -9;
    uint64_t flags; struct unix_socket* socket = fd_socket(r->rdi, &flags); if (!socket) return -88;
    fd_pin(description); int64_t result = ipc_socket_call(socket, flags, r); fd_unpin(description); return result;
}
