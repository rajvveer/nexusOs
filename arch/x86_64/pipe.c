/* Anonymous byte pipes with bounded storage and atomic PIPE_BUF writes.
 * The ring is kept in single pages allocated as data first reaches them (Linux pipe buffers): no physically contiguous
 * 64 KiB allocation, which failed under memory pressure (pipe2 ENOMEM killed Chrome's zygote), and no memory for pipes
 * that never carry much. */
#include "native.h"
#include "../../kernel/string.h"

#define PIPE_BUF 4096U
#define PIPE_PAGE 4096U
#define PIPE_MAX_PAGES 256U   /* Linux /proc/sys/fs/pipe-max-size: 1 MiB */
struct pipe;
struct pipe_end { struct pipe* pipe; bool write, closed, packet; unsigned users; };   /* users: open file descriptions; packet: abi3b O_DIRECT */
/* Ring pages by real user (Linux account_pipe_buffers): capacities count, whether used or not. An unprivileged user above
 * fs.pipe-user-pages-soft gets new pipes of two pages, above fs.pipe-user-pages-hard none. */
struct pipe_user { struct pipe_user* next; uint32_t uid; uint64_t pages; };
/* abi3b: pipe2(O_DIRECT) packet mode (Linux PIPE_BUF_FLAG_PACKET): each write through a packet end stores packets of at
 * most PIPE_BUF bytes; a read returns at most one packet and drops what it leaves of it. Boundaries are tracked only
 * once a packet was written: the first `plain` bytes, then `segs` entries (length | SEG_PACKET); used = plain + sum. */
#define PIPE_SEGMENTS 256U
#define SEG_PACKET 0x80000000U
struct pipe {
    struct pipe_user* user;
    struct pipe_end ends[2];
    uint8_t* pages[PIPE_MAX_PAGES];   /* the ring, page by page; NULL until first written */
    unsigned capacity, head, used;
    uint32_t uid, gid, mode;   /* mode: its own inode's, 0600 until an fchmod */
    uint64_t id;
    unsigned writers_seen;   /* named pipes (fifo.c): write ends opened so far (Linux pipe->w_counter) */
    unsigned plain, seg_head, segs;   /* abi3b: packet boundaries (above) */
    uint32_t seg[PIPE_SEGMENTS];
    uint32_t holder[2];      /* by end: the thread whose splice is under way (pipe_hold), 0 none */
};
static void seg_added(struct pipe* p, unsigned bytes, bool packet) {   /* bytes appended at the tail */
    if (!packet && !p->segs) { p->plain += bytes; return; }
    unsigned last = (p->seg_head + p->segs - 1) % PIPE_SEGMENTS;
    if (!packet && !(p->seg[last] & SEG_PACKET)) { p->seg[last] += bytes; return; }
    if (p->segs == PIPE_SEGMENTS) panic("pipe packet table full");
    p->seg[(p->seg_head + p->segs++) % PIPE_SEGMENTS] = bytes | (packet ? SEG_PACKET : 0);
}
static void seg_removed(struct pipe* p, unsigned bytes) {   /* bytes gone from the head */
    unsigned take = bytes < p->plain ? bytes : p->plain; p->plain -= take; bytes -= take;
    while (bytes && p->segs) {
        uint32_t* s = &p->seg[p->seg_head]; unsigned length = *s & ~SEG_PACKET;
        if (bytes < length) { *s -= bytes; return; }
        bytes -= length; p->seg_head = (p->seg_head + 1) % PIPE_SEGMENTS; p->segs--;
    }
}
static unsigned seg_head_packet(const struct pipe* p) {   /* the packet at the head (0: plain bytes come first) */
    return !p->plain && p->segs && (p->seg[p->seg_head] & SEG_PACKET) ? p->seg[p->seg_head] & ~SEG_PACKET : 0;
}
static unsigned seg_plain_run(const struct pipe* p) {   /* plain bytes before the first packet */
    unsigned run = p->plain;
    for (unsigned i = 0; i < p->segs; i++) { uint32_t s = p->seg[(p->seg_head + i) % PIPE_SEGMENTS]; if (s & SEG_PACKET) break; run += s; }
    return run;
}
_Static_assert(sizeof(struct pipe) <= 4096, "pipe record size");
/* A splice between a pipe and a file or socket (kabi3.c splice_copy) sleeps between counting the pipe's bytes or its room and
 * moving them. Its end of the pipe is its own that long, as with Linux's pipe lock: to others the pipe is empty or full. */
static bool held(const struct pipe* pipe, bool write) { return pipe->holder[write] && pipe->holder[write] != task_tid(); }
static uint64_t next_id;
static void pages_free(uint8_t** pages, unsigned count) {
    for (unsigned i = 0; i < count; i++) if (pages[i]) { page_free((uint64_t)pages[i]); pages[i] = NULL; }
}
/* The pages a write of `bytes` at `position` will use (false: no memory for one of them). */
static bool ring_reserve(struct pipe* pipe, unsigned position, unsigned bytes) {
    while (bytes) {
        unsigned index = position / PIPE_PAGE, part = PIPE_PAGE - position % PIPE_PAGE; if (part > bytes) part = bytes;
        if (!pipe->pages[index] && !(pipe->pages[index] = (void*)page_alloc())) return false;
        bytes -= part; position = (position + part) % pipe->capacity;
    }
    return true;
}
/* Copies `bytes` between the ring at `position` (wrapping, pages present) and the iovecs at `done`. */
static void ring_copy(struct pipe* pipe, unsigned position, const struct iovec64* vectors, unsigned count, uint64_t done,
                      unsigned bytes, bool write) {
    while (bytes) {
        unsigned index = position / PIPE_PAGE, offset = position % PIPE_PAGE, part = PIPE_PAGE - offset;
        if (part > bytes) part = bytes;
        if (!pipe->pages[index]) panic("pipe ring page missing");
        iov_copy(vectors, count, done, pipe->pages[index] + offset, part, write);
        done += part; bytes -= part; position = (position + part) % pipe->capacity;
    }
}
void pipe_owner(struct pipe_end* end, struct linux_stat* st) {
    st->uid = credentials_visible_id(end->pipe->uid, false);
    st->gid = credentials_visible_id(end->pipe->gid, true);
    st->mode = 0010000 | end->pipe->mode;
}
int pipe_chmod(struct pipe_end* end, uint32_t mode) {
    struct pipe* p = end->pipe;
    if (p->uid != credentials_kernel_id(credentials_current(), false, 3) && !credentials_capable_wrt(p->uid, p->gid, 3)) return -1;   /* CAP_FOWNER */
    p->mode = mode & 07777; return 0;
}
int pipe_chown(struct pipe_end* end, uint32_t uid, uint32_t gid) {
    struct pipe* p = end->pipe;
    struct credentials* who = credentials_current();
    if (uid != ~0U && !credentials_kernel_from_visible(uid, false, &uid)) return -22;
    if (gid != ~0U && !credentials_kernel_from_visible(gid, true, &gid)) return -22;
    if (!credentials_capable_wrt(p->uid, p->gid, 0)) {   /* CAP_CHOWN over the pipe */
        if (p->uid != credentials_kernel_id(who, false, 3) || (uid != ~0U && uid != p->uid)) return -1;
        if (gid != ~0U && gid != p->gid && !credentials_in_group(who, gid, false)) return -1;
    }
    if (uid != ~0U) p->uid = uid;
    if (gid != ~0U) p->gid = gid;
    return 0;
}
uint64_t pipe_identity(struct pipe_end* end) { return end->pipe->id; }
unsigned pipe_available(struct pipe_end* end) { return end->pipe->used; }
static bool packets_full(const struct pipe* p) {   /* every slot holds a packet: a packet write waits, however many bytes are free */
    unsigned slots = p->capacity / PIPE_PAGE; if (slots > PIPE_SEGMENTS - 1) slots = PIPE_SEGMENTS - 1;
    return p->segs >= slots;
}
uint32_t pipe_ready(struct pipe_end* end) {
    struct pipe* pipe = end->pipe;
    if (held(pipe, end->write)) return end->write && pipe->ends[0].closed ? 8U : 0;
    /* kabi3: writable while a page-sized slot is free, as Linux's page-buffer pipes (pipe_full; LTP epoll_wait06) */
    uint32_t slot = pipe->capacity < 4096 ? pipe->capacity : 4096;
    return end->write ? (pipe->capacity - pipe->used >= slot && !(end->packet && packets_full(pipe)) ? 4U : 0) | (pipe->ends[0].closed ? 8U : 0) :
                        (pipe->used ? 1U : 0) | (pipe->ends[1].closed ? 16U : 0);
}
static struct pipe_user* pipe_users;
static bool pipe_unprivileged(void) {   /* CAP_SYS_RESOURCE, CAP_SYS_ADMIN */
    return !credentials_capable(credentials_current(), NULL, 24) && !credentials_capable(credentials_current(), NULL, 21);
}
static bool pipe_over(const struct pipe_user* user, uint64_t more, const char* knob) {
    int64_t limit = kabi3_knob(knob); return limit > 0 && user->pages + more > (uint64_t)limit;
}
static void pipe_uncharge(struct pipe_user* user, uint64_t pages) {
    if (user->pages -= pages) return;
    struct pipe_user** link = &pipe_users; while (*link != user) link = &(*link)->next;
    *link = user->next; kfree(user, sizeof(*user));
}
static int pipe_charge(struct pipe* pipe) {   /* a new pipe: its capacity to the caller's account, cut to two pages above the soft limit */
    uint32_t uid = credentials_kernel_id(credentials_current(), false, 0); bool limited = pipe_unprivileged();
    struct pipe_user* user = pipe_users; while (user && user->uid != uid) user = user->next;
    if (!user) {
        if (!(user = kalloc(sizeof(*user)))) return -12;
        *user = (struct pipe_user){pipe_users, uid, 0}; pipe_users = user;
    }
    uint64_t pages = pipe->capacity / PIPE_PAGE;
    if (limited && pages > 2 && pipe_over(user, pages, "sys/fs/pipe-user-pages-soft")) { pages = 2; pipe->capacity = 2 * PIPE_PAGE; }
    if (limited && pipe_over(user, pages, "sys/fs/pipe-user-pages-hard")) { pipe_uncharge(user, 0); return -23; }
    user->pages += pages; pipe->user = user; return 0;
}
void pipe_close(struct pipe_end* end) {
    if (end->closed || !end->users) panic("pipe endpoint closed twice");
    if (--end->users) return;   /* another description (a reopen through /proc/PID/fd/N) still uses this end */
    struct pipe* pipe = end->pipe; end->closed = true;
    task_wake_channel(pipe);
    event_source_changed(&pipe->ends[0], 0); event_source_changed(&pipe->ends[1], 0);
    if (pipe->ends[0].closed && pipe->ends[1].closed) {
        pipe_uncharge(pipe->user, pipe->capacity / PIPE_PAGE);
        pages_free(pipe->pages, PIPE_MAX_PAGES); page_free((uint64_t)pipe);
    }
}
/* open(2) through /proc/PID/fd/N of a pipe (Linux fifo_open on the pipe inode): the read or write end by the requested
 * access mode, whichever end N is - e.g. open("/dev/stdin") when stdin is a pipe, bash process substitution. An end
 * whose last user closed comes back (a new reader or writer of the same pipe). */
struct pipe_end* pipe_reopen(struct pipe_end* any, bool write) {
    struct pipe_end* end = &any->pipe->ends[write ? 1 : 0];
    if (write) any->pipe->writers_seen++;
    if (end->closed) { end->closed = false; end->users = 1; }
    else if (end->users == 0xFFFFFFFFU) return NULL;
    else end->users++;
    task_wake_channel(end->pipe); event_source_changed(&end->pipe->ends[0], 0); event_source_changed(&end->pipe->ends[1], 0);
    return end;
}
static unsigned pipe_default_capacity(void) {   /* kabi3: Linux alloc_pipe_info: 16 pages, or pipe-max-size for an unprivileged task */
    int64_t max = kabi3_knob("sys/fs/pipe-max-size");
    if (max > 0 && max < 65536 && !credentials_capable(credentials_current(), NULL, 24)) { unsigned c = PIPE_BUF; while (c * 2 <= (uint64_t)max) c *= 2; return c; }
    return 65536;
}
/* A named pipe (fifo.c): both ends closed until open(2) of the FIFO reopens one; freed when both close again. */
struct pipe_end* pipe_create_named(void) {
    struct pipe* pipe = (void*)page_alloc(); if (!pipe) return NULL;
    pipe->capacity = pipe_default_capacity(); pipe->id = ++next_id;   /* kabi3: fs.pipe-max-size bounds unprivileged pipes */
    if (pipe_charge(pipe)) { page_free((uint64_t)pipe); return NULL; }
    for (unsigned i = 0; i < 2; i++) pipe->ends[i] = (struct pipe_end){pipe, i != 0, true, false, 0};
    return &pipe->ends[0];
}
bool pipe_end_open(struct pipe_end* any, bool write) { return !any->pipe->ends[write ? 1 : 0].closed; }
unsigned pipe_writers_seen(struct pipe_end* any) { return any->pipe->writers_seen; }
int pipe_wait(struct pipe_end* any) { return task_wait_channel(any->pipe); }
int pipe_create(uint64_t address, uint64_t flags) {
    if (flags & ~(0x80000ULL | 0x800ULL | 0x4000ULL)) return -22;   /* abi3b: + O_DIRECT (packets) */
    if (!accessible(address, 8, true)) return -14;
    struct pipe* pipe = (void*)page_alloc(); if (!pipe) return -12;   /* zeroed: no ring pages yet */
    pipe->capacity = pipe_default_capacity();   /* kabi3: fs.pipe-max-size bounds unprivileged pipes */
    int refused = pipe_charge(pipe); if (refused) { page_free((uint64_t)pipe); return refused; }
    pipe->id = ++next_id;
    pipe->uid = credentials_kernel_id(credentials_current(), false, 3);
    pipe->gid = credentials_kernel_id(credentials_current(), true, 3); pipe->mode = 0600;
    for (unsigned i = 0; i < 2; i++) pipe->ends[i] = (struct pipe_end){pipe, i != 0, false, (flags & 0x4000) != 0, 1};
    int read = fd_create_pipe(&pipe->ends[0], false, flags);
    if (read < 0) { pipe_uncharge(pipe->user, pipe->capacity / PIPE_PAGE); page_free((uint64_t)pipe); return read; }
    int write = fd_create_pipe(&pipe->ends[1], true, flags);
    if (write < 0) { pipe->ends[1].closed = true; pipe->ends[1].users = 0; fd_close(read); return write; }
    int ends[2] = {read, write}; if (copy_to_user((void*)address, ends, sizeof(ends))) { fd_close(read); fd_close(write); return -14; } return 0;
}
void task_wait_briefly(const volatile unsigned* word, unsigned seen);   /* process.c */
uint64_t task_yields(void);   /* process.c: changes when the task slept */
int64_t pipe_io(struct pipe_end* end, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, bool nonblock) {
    if (write != end->write) return -9;
    if (!total) return 0;
    if (total > 0x7FFFF000) total = 0x7FFFF000;
    struct pipe* pipe = end->pipe; uint64_t done = 0;
    bool brief = true;   /* a blocked spell first waits a moment for the other end (task_wait_briefly), then sleeps */
    for (;;) {
        if (write && pipe->ends[0].closed) {
            signals_enqueue(signals_current(), 13, 0, task_visible_pid(task_pid()), task_kernel_uid(), 0, false);
            return done ? (int64_t)done : -32;
        }
        uint64_t yields = task_yields(); bool busy = held(pipe, write);
        unsigned room = busy ? 0 : write ? pipe->capacity - pipe->used : pipe->used;
        bool packet_write = write && end->packet;   /* abi3b: O_DIRECT - one packet of at most PIPE_BUF per pass, a slot each */
        if (packet_write && (packets_full(pipe) || room < (total - done < PIPE_BUF ? total - done : PIPE_BUF))) room = 0;
        if (!write && !room && !busy && pipe->ends[1].closed) return 0;
        if (!room || (write && total <= PIPE_BUF && room < total)) {
            if (nonblock) return done ? (int64_t)done : -11;
            if (brief) { brief = false; task_wait_briefly(&pipe->used, pipe->used); continue; }
            brief = true;
            int error = task_wait_channel(pipe); if (error) return done ? (int64_t)done : error;
            continue;
        }
        unsigned bytes = total - done < room ? (unsigned)(total - done) : room;
        unsigned packet = write ? 0 : seg_head_packet(pipe), discard = 0;
        if (packet_write && bytes > PIPE_BUF) bytes = PIPE_BUF;
        if (!write && pipe->segs) {   /* abi3b: up to the next packet, or the packet at the head (the rest of it dropped) */
            unsigned run = packet ? packet : seg_plain_run(pipe);
            if (bytes > run) bytes = run;
            if (packet) discard = packet - bytes;
        }
        if (!iov_access(vectors, count, done, bytes, !write)) return done ? (int64_t)done : -14;
        if (task_yields() != yields) continue;   /* it waited for a disk access of somebody who may have used the pipe: look again */
        unsigned position = write ? (pipe->head + pipe->used) % pipe->capacity : pipe->head;
        if (write && !ring_reserve(pipe, position, bytes)) return done ? (int64_t)done : -12;
        ring_copy(pipe, position, vectors, count, done, bytes, write);
        if (write) { pipe->used += bytes; seg_added(pipe, bytes, packet_write); }
        else { pipe->head = (pipe->head + bytes + discard) % pipe->capacity; pipe->used -= bytes + discard; seg_removed(pipe, bytes + discard); }
        done += bytes; brief = true; task_wake_channel(pipe);
        event_source_changed(&pipe->ends[0], write ? 1 : 0);
        event_source_changed(&pipe->ends[1], write ? 0 : 4);
        if (!write || done == total) return done;
    }
}
int64_t pipe_control(struct pipe_end* end, uint64_t command, uint64_t argument) {
    struct pipe* pipe = end->pipe;
    if (command == 1032) return pipe->capacity;
    if (command != 1031 || argument > 0x40000000) return -22;
    unsigned capacity = PIPE_BUF;
    while (capacity < argument) capacity *= 2;
    if (capacity > PIPE_MAX_PAGES * PIPE_PAGE) return -1;   /* EPERM past pipe-max-size (an unprivileged Linux task) */
    if (argument > (uint64_t)kabi3_knob("sys/fs/pipe-max-size") && !credentials_capable(credentials_current(), NULL, 24)) return -1;   /* kabi3: the sysctl */
    if (capacity < pipe->used || (pipe->holder[1] && capacity < pipe->capacity)) return -16;
    if (capacity == pipe->capacity) return capacity;
    uint64_t before = pipe->capacity / PIPE_PAGE, after = capacity / PIPE_PAGE;   /* Linux pipe_set_size: growing past the user's limits is refused, shrinking never */
    if (after > before && pipe_unprivileged() && (pipe_over(pipe->user, after - before, "sys/fs/pipe-user-pages-soft") || pipe_over(pipe->user, after - before, "sys/fs/pipe-user-pages-hard"))) return -1;
    /* the bytes in order into a fresh ring of the new size, page by page */
    uint8_t* fresh[PIPE_MAX_PAGES] = {0};
    unsigned need = (pipe->used + PIPE_PAGE - 1) / PIPE_PAGE;
    for (unsigned i = 0; i < need; i++) if (!(fresh[i] = (void*)page_alloc())) { pages_free(fresh, need); return -12; }
    for (unsigned moved = 0; moved < pipe->used;) {
        unsigned from = (pipe->head + moved) % pipe->capacity;
        unsigned part = PIPE_PAGE - from % PIPE_PAGE, room = PIPE_PAGE - moved % PIPE_PAGE;
        if (part > room) part = room;
        if (part > pipe->used - moved) part = pipe->used - moved;
        memcpy(fresh[moved / PIPE_PAGE] + moved % PIPE_PAGE, pipe->pages[from / PIPE_PAGE] + from % PIPE_PAGE, part);
        moved += part;
    }
    pages_free(pipe->pages, PIPE_MAX_PAGES);
    memcpy(pipe->pages, fresh, sizeof(fresh)); pipe->capacity = capacity; pipe->head = 0;
    pipe->user->pages += after; pipe_uncharge(pipe->user, before);
    task_wake_channel(pipe); event_source_changed(&pipe->ends[1], 4); return capacity;
}
/* ---- splice/tee/vmsplice (kabi3.c) ---- */
unsigned pipe_room(struct pipe_end* end) { return end->pipe->capacity - end->pipe->used; }
static void pipe_changed(struct pipe* pipe) {
    task_wake_channel(pipe); event_source_changed(&pipe->ends[0], 1); event_source_changed(&pipe->ends[1], 4);
}
bool pipe_busy(struct pipe_end* end) { return held(end->pipe, end->write); }
void pipe_hold(struct pipe_end* end, bool on) {   /* only after pipe_busy() said no */
    end->pipe->holder[end->write] = on ? task_tid() : 0; if (!on) pipe_changed(end->pipe);
}
/* The first `count` buffered bytes into user memory, left in the pipe. */
int64_t pipe_peek_user(struct pipe_end* end, uint64_t address, uint64_t count) {
    struct pipe* pipe = end->pipe; if (count > pipe->used) count = pipe->used;
    struct iovec64 v = {address, count};
    if (!iov_access(&v, 1, 0, count, true)) return -14;
    ring_copy(pipe, pipe->head, &v, 1, 0, (unsigned)count, false); return (int64_t)count;
}
void pipe_consume(struct pipe_end* end, uint64_t count) {
    struct pipe* pipe = end->pipe; if (count > pipe->used) count = pipe->used;
    pipe->head = (pipe->head + (unsigned)count) % pipe->capacity; pipe->used -= (unsigned)count; seg_removed(pipe, (unsigned)count); pipe_changed(pipe);
}
/* Bytes from pipe `in` to pipe `out` (tee: `in` keeps them), waiting for data and room unless nonblock. */
int64_t pipe_splice(struct pipe_end* in, struct pipe_end* out, uint64_t length, bool nonblock, bool tee) {
    struct pipe *a = in->pipe, *b = out->pipe;
    if (a == b || in->write || !out->write) return -22;
    for (;;) {
        if (held(a, false) || !a->used) {
            if (!held(a, false) && a->ends[1].closed) return 0;
            if (nonblock) return -11;
            int e = task_wait_channel(a); if (e) return e;
            continue;
        }
        if (b->ends[0].closed) { signals_enqueue(signals_current(), 13, 0, task_visible_pid(task_pid()), task_kernel_uid(), 0, false); return -32; }
        if (held(b, true) || b->used == b->capacity) {
            if (nonblock) return -11;
            int e = task_wait_channel(b); if (e) return e;
            continue;
        }
        break;
    }
    unsigned n = a->used, room = b->capacity - b->used;
    if (n > room) n = room;
    if (n > length) n = (unsigned)length;
    unsigned to = (b->head + b->used) % b->capacity;
    if (!ring_reserve(b, to, n)) return -12;
    for (unsigned done = 0; done < n;) {
        unsigned from = (a->head + done) % a->capacity, at = (to + done) % b->capacity;
        unsigned part = PIPE_PAGE - from % PIPE_PAGE, space = PIPE_PAGE - at % PIPE_PAGE;
        if (part > space) part = space;
        if (part > n - done) part = n - done;
        memcpy(b->pages[at / PIPE_PAGE] + at % PIPE_PAGE, a->pages[from / PIPE_PAGE] + from % PIPE_PAGE, part);
        done += part;
    }
    b->used += n; seg_added(b, n, false); pipe_changed(b);   /* (abi3b: spliced data arrives as plain bytes) */
    if (!tee) { a->head = (a->head + n) % a->capacity; a->used -= n; seg_removed(a, n); pipe_changed(a); }
    return n;
}
