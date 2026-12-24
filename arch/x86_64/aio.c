/* Linux native AIO (kabi3, wave 3): io_setup (206), io_destroy (207), io_getevents (208), io_submit (209),
 * io_cancel (210), io_pgetevents (333) - the ABI libaio, fio's libaio engine, MariaDB/InnoDB and QEMU use.
 * A context is Linux's struct aio_ring mapped into the process (the context id is its address, AIO_RING_MAGIC, so
 * libaio reaps completions from user space). IOCB_CMD_PREAD/PWRITE/PREADV/PWRITEV/FSYNC/FDSYNC run when submitted -
 * as Linux does for every file not opened O_DIRECT on an AIO-capable block device - and post their io_event at
 * once (IOCB_FLAG_RESFD signals the eventfd); IOCB_CMD_POLL completes when the file becomes ready (an event hook
 * wakes io_getevents; its eventfd fires when the process next submits or waits on the context) and is the one kind
 * io_cancel takes back (-EINPROGRESS, the event carries -EINTR... as Linux 4.19+: the io_event goes through the ring).
 * Limits: /proc/sys/fs/aio-max-nr 65536 events in all (EAGAIN beyond); exec and exit drop the process's contexts.
 * Locking: the big kernel lock. */
#include "native.h"
#include "uaccess.h"
#include "../../kernel/string.h"

#define RING_MAGIC 0xA10A10A1U
#define MAX_EVENTS 65536U
struct aio_poll { struct aio_poll* next; struct poll_hook hook; uint64_t data, iocb; uint32_t events, seen; struct open_file *file, *resfd; };
struct aio_ctx {
    struct aio_ctx* next; uint32_t pid; uint64_t ring, bytes; uint32_t nr, requested, inflight, tail;
    struct aio_poll* polls; bool dead;
};
static struct aio_ctx* contexts;
static uint32_t reserved_events;

static int64_t sys(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct registers r; memset(&r, 0, sizeof(r));
    r.rax = nr; r.rdi = a; r.rsi = b; r.rdx = c; r.r10 = d; r.r8 = e; r.r9 = f;
    r.cs = USER_CS; r.ss = USER_DS; r.flags = 0x202; r.vector = IOURING_SYSCALL_VECTOR;
    native_dispatch(&r); return (int64_t)r.rax;
}
static struct aio_ctx* lookup(uint64_t id) {
    for (struct aio_ctx* c = contexts; c; c = c->next) if (c->ring == id && c->pid == task_pid() && !c->dead) return c;
    return NULL;
}
static uint32_t ring_head(struct aio_ctx* c) { uint32_t head = 0; copy_from_user(&head, (const void*)(c->ring + 8), 4); return head % c->nr; }
static uint32_t ring_used(struct aio_ctx* c) { uint32_t head = ring_head(c); return (c->tail + c->nr - head) % c->nr; }
static void post(struct aio_ctx* c, uint64_t data, uint64_t iocb, int64_t res, struct open_file* resfd) {
    int64_t event[4] = {(int64_t)data, (int64_t)iocb, res, 0};
    copy_to_user((void*)(c->ring + 32 + (uint64_t)c->tail * 32), event, 32);
    c->tail = (c->tail + 1) % c->nr;
    __atomic_thread_fence(__ATOMIC_RELEASE); uput32(c->ring + 12, c->tail);
    if (c->inflight) c->inflight--;
    if (resfd) { struct event_counter* counter = fd_counter(resfd); if (counter) counter_signal(counter); }
    task_wake_channel(c);
}
static void poll_free(struct aio_ctx* c, struct aio_poll* p) {
    for (struct aio_poll** link = &c->polls; *link; link = &(*link)->next) if (*link == p) { *link = p->next; break; }
    if (p->hook.linked) event_hook_remove(&p->hook);
    fd_unpin(p->file); if (p->resfd) fd_unpin(p->resfd);
    kfree(p, sizeof(*p));
}
static void poll_scan(struct aio_ctx* c) {
    for (struct aio_poll *p = c->polls, *next; p; p = next) {
        next = p->next;
        if (p->seen == p->hook.fired) continue;
        p->seen = p->hook.fired;
        uint32_t ready = fd_ready(p->file) & (p->events | 0x18);
        if (ready) { post(c, p->data, p->iocb, ready, p->resfd); poll_free(c, p); }
    }
}
static void context_free(struct aio_ctx* c, bool unmap) {
    while (c->polls) poll_free(c, c->polls);
    for (struct aio_ctx** link = &contexts; *link; link = &(*link)->next) if (*link == c) { *link = c->next; break; }
    if (unmap) native_scratch_unmap(c->ring, c->bytes);
    reserved_events -= c->requested < reserved_events ? c->requested : reserved_events;
    kfree(c, sizeof(*c));
}
static int64_t setup(uint32_t nr_events, uint64_t address) {
    uint64_t current_id; if (!accessible(address, 8, true) || copy_from_user(&current_id, (const void*)address, 8)) return -14;
    if (current_id || !nr_events || nr_events > MAX_EVENTS) return -22;
    if (reserved_events + nr_events > MAX_EVENTS) return -11;
    uint64_t bytes = (32 + ((uint64_t)nr_events + 1) * 32 + 4095) & ~4095ULL;
    struct aio_ctx* c = kalloc(sizeof(*c)); if (!c) return -12;
    uint64_t ring = native_scratch_map(bytes); if ((int64_t)ring < 0) { kfree(c, sizeof(*c)); return (int64_t)ring; }
    c->ring = ring; c->bytes = bytes; c->nr = (uint32_t)((bytes - 32) / 32); c->requested = nr_events; c->pid = task_pid();
    uint32_t header[8] = {0, c->nr, 0, 0, RING_MAGIC, 1, 0, 32};   /* id, nr, head, tail, magic, compat, incompat, header_length */
    if (copy_to_user((void*)ring, header, 32) || uput64(address, ring)) { native_scratch_unmap(ring, bytes); kfree(c, sizeof(*c)); return -14; }
    reserved_events += nr_events; c->next = contexts; contexts = c;
    return 0;
}
static int64_t submit_one(struct aio_ctx* c, uint64_t iocb_address) {
    uint8_t iocb[64]; if (copy_from_user(iocb, (const void*)iocb_address, 64)) return -14;
    uint64_t data, buf, nbytes, reserved2; int64_t offset; uint32_t key, fildes, flags, resfd; int32_t rw_flags; uint16_t opcode;
    memcpy(&data, iocb, 8); memcpy(&key, iocb + 8, 4); memcpy(&rw_flags, iocb + 12, 4); memcpy(&opcode, iocb + 16, 2);
    memcpy(&fildes, iocb + 20, 4); memcpy(&buf, iocb + 24, 8); memcpy(&nbytes, iocb + 32, 8); memcpy(&offset, iocb + 40, 8);
    memcpy(&reserved2, iocb + 48, 8); memcpy(&flags, iocb + 56, 4); memcpy(&resfd, iocb + 60, 4);
    if (reserved2 || key) return -22;
    if (flags & ~3U) return -22;   /* IOCB_FLAG_RESFD | IOCB_FLAG_IOPRIO */
    if ((int64_t)nbytes < 0 || (opcode <= 1 && (nbytes > 0x7FFFFFFFFFFFFFFFULL))) return -22;
    struct open_file* event_file = NULL;
    if (flags & 1) { event_file = fd_lookup(resfd); if (!event_file) return -9; if (!fd_counter(event_file)) return -22; }
    struct open_file* f = fd_lookup(fildes); if (!f) return -9;
    if (ring_used(c) + c->inflight + 1 >= c->nr) return -11;
    int64_t res;
    switch (opcode) {
    case 0: case 1: case 7: case 8: {   /* PREAD, PWRITE, PREADV, PWRITEV */
        bool write = opcode == 1 || opcode == 8, vector = opcode >= 7;
        uint64_t status = fd_status_flags(f);
        if (write ? !(status & 3) : (status & 3) == 1) return -9;
        if (rw_flags & ~0x1F) return -95;
        bool stream = fd_pollable(f);
        /* abi3b: RWF_NOWAIT on a stream (pipe, socket): EAGAIN instead of blocking io_submit (Linux FMODE_NOWAIT; LTP io_submit04) */
        bool nowait = stream && (rw_flags & 8); uint64_t saved = nowait ? fd_flags_exchange(f, status | 0x800) : 0;
        if (vector) res = rw_flags || !stream ? sys(write ? 328 : 327, fildes, buf, nbytes, stream ? ~0ULL : (uint64_t)offset, 0, (uint32_t)rw_flags) : sys(write ? 20 : 19, fildes, buf, nbytes, 0, 0, 0);
        else res = stream ? sys(write ? 1 : 0, fildes, buf, nbytes, 0, 0, 0) : sys(write ? 18 : 17, fildes, buf, nbytes, (uint64_t)offset, 0, 0);
        if (nowait) fd_flags_exchange(f, (fd_status_flags(f) & ~0x800ULL) | (saved & 0x800));
        break;
    }
    case 2: case 3: res = sys(opcode == 2 ? 74 : 75, fildes, 0, 0, 0, 0, 0); break;   /* FSYNC, FDSYNC */
    case 5: {   /* POLL: aio_buf holds the events */
        if (offset || nbytes || rw_flags || (buf >> 32)) return -22;
        uint32_t ready = fd_ready(f) & ((uint32_t)buf | 0x18);
        if (ready) { res = ready; break; }
        struct aio_poll* p = kalloc(sizeof(*p)); if (!p) return -12;
        p->data = data; p->iocb = iocb_address; p->events = (uint32_t)buf; p->file = f; fd_pin(f);
        if (event_file) { p->resfd = event_file; fd_pin(event_file); }
        event_hook_add(&p->hook, fd_event_source(f), c); p->seen = p->hook.fired;
        p->next = c->polls; c->polls = p; c->inflight++;
        return 0;
    }
    default: return -22;
    }
    c->inflight++;
    post(c, data, iocb_address, res, event_file);
    return 0;
}
static int64_t submit_call(uint64_t id, int64_t count, uint64_t list) {
    if (count < 0) return -22;
    struct aio_ctx* c = lookup(id); if (!c) return -22;
    if (count && !accessible(list, (uint64_t)count * 8, false)) return -14;
    poll_scan(c);
    int64_t done = 0;
    for (; done < count; done++) {
        uint64_t iocb; if (copy_from_user(&iocb, (const void*)(list + (uint64_t)done * 8), 8)) return done ? done : -14;
        int64_t e = submit_one(c, iocb); if (e) return done ? done : e;
    }
    return done;
}
static int64_t getevents_call(uint64_t id, int64_t min_nr, int64_t nr, uint64_t events, uint64_t timeout, uint64_t sigset) {
    struct aio_ctx* c = lookup(id); if (!c) return -22;
    if (min_nr < 0 || nr < 0 || min_nr > nr) return -22;
    if (nr && !accessible(events, (uint64_t)nr * 32, true)) return -14;
    uint64_t deadline = 0; bool poll_only = false;
    if (timeout) {
        int64_t ts[2]; if (!accessible(timeout, 16, false) || copy_from_user(ts, (const void*)timeout, 16)) return -14;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -22;
        uint64_t ns = (uint64_t)ts[0] * 1000000000ULL + (uint64_t)ts[1];
        poll_only = !ns; deadline = native_clock_ns() + ns;
    }
    if (sigset) {   /* io_pgetevents: struct __aio_sigset {sigmask, sigsetsize} */
        uint64_t s[2]; if (!accessible(sigset, 16, false) || copy_from_user(s, (const void*)sigset, 16)) return -14;
        if (s[0]) { int e = signals_wait_mask(s[0], s[1]); if (e) return e; }
    }
    int64_t got = 0;
    for (;;) {
        poll_scan(c);
        uint32_t head = ring_head(c);
        while (got < nr && head != c->tail) {
            int64_t event[4]; copy_from_user(event, (const void*)(c->ring + 32 + (uint64_t)head * 32), 32);
            if (copy_to_user((void*)(events + (uint64_t)got * 32), event, 32)) return got ? got : -14;
            head = (head + 1) % c->nr; got++;
        }
        uput32(c->ring + 8, head);
        if (got >= min_nr || poll_only || c->dead) return got;
        int e = deadline ? task_wait_until(c, deadline) : task_wait_channel(c);
        c = lookup(id); if (!c) return got ? got : -22;
        if (e == -110) { poll_scan(c); if (ring_head(c) == c->tail) return got; continue; }
        if (e) return got ? got : e;
    }
}
static int64_t cancel_call(uint64_t id, uint64_t iocb, uint64_t result) {
    (void)result;
    uint64_t data; if (copy_from_user(&data, (const void*)iocb, 8)) return -14;   /* the iocb is read before the context (Linux) */
    struct aio_ctx* c = lookup(id); if (!c) return -22;
    for (struct aio_poll* p = c->polls; p; p = p->next) if (p->iocb == iocb && p->data == data) {
        post(c, p->data, p->iocb, -4, p->resfd); poll_free(c, p); return -115;   /* EINPROGRESS: the event is in the ring */
    }
    return -22;
}
static int64_t destroy_call(uint64_t id) {
    struct aio_ctx* c = lookup(id); if (!c) return -22;
    c->dead = true; task_wake_channel(c);
    context_free(c, true); return 0;
}
void aio_exit(uint32_t pid) {   /* exec / exit: the old image's contexts (their rings went or go with the address space) */
    for (bool again = true; again;) {
        again = false;
        for (struct aio_ctx* c = contexts; c; c = c->next) if (c->pid == pid) { c->dead = true; task_wake_channel(c); context_free(c, false); again = true; break; }
    }
}
unsigned aio_objects(void) { unsigned n = 0; for (struct aio_ctx* c = contexts; c; c = c->next) n++; return n; }
int64_t aio_call(struct registers* r) {
    switch (r->rax) {
    case 206: return setup((uint32_t)r->rdi, r->rsi);
    case 207: return destroy_call(r->rdi);
    case 208: return getevents_call(r->rdi, (int64_t)r->rsi, (int64_t)r->rdx, r->r10, r->r8, 0);
    case 209: return submit_call(r->rdi, (int64_t)r->rsi, r->rdx);
    case 210: return cancel_call(r->rdi, r->rsi, r->rdx);
    case 333: return getevents_call(r->rdi, (int64_t)r->rsi, (int64_t)r->rdx, r->r10, r->r8, r->r9);
    }
    return -38;
}
