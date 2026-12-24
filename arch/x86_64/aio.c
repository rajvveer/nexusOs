/* Linux native AIO (kabi3, wave 3): io_setup (206), io_destroy (207), io_getevents (208), io_submit (209),
 * io_cancel (210), io_pgetevents (333) - the ABI libaio, fio's libaio engine, MariaDB/InnoDB and QEMU use.
 * A context is Linux's struct aio_ring mapped into the process (the context id is its address, AIO_RING_MAGIC, so
 * libaio reaps completions from user space). IOCB_CMD_PREAD/PWRITE/PREADV/PWRITEV/FSYNC/FDSYNC run when submitted -
 * as Linux does for every file not opened O_DIRECT on an AIO-capable block device - and post their io_event at
 * once (IOCB_FLAG_RESFD signals the eventfd); IOCB_CMD_POLL completes when the file becomes ready (an event hook
 * wakes io_getevents; its eventfd fires when the process next submits or waits on the context) and is the one kind
 * io_cancel takes back (-EINPROGRESS, the event carries -EINTR... as Linux 4.19+: the io_event goes through the ring).
 * Limits: /proc/sys/fs/aio-max-nr 65536 events in all (EAGAIN beyond); exec and exit drop the process's contexts.
 * Locking: the big kernel lock. The calls that io_submit makes may sleep, and another thread may destroy the context
 * meanwhile: every call holds the context it works on; a destroyed one is off the list, dead, and takes no more events. */
#include "native.h"
#include "uaccess.h"
#include "../../kernel/string.h"

#define RING_MAGIC 0xA10A10A1U
#define MAX_EVENTS 65536U
struct aio_poll { struct aio_poll* next; struct poll_hook hook; uint64_t data, iocb; uint32_t events, seen; struct open_file *file, *resfd; };
struct aio_ctx {
    struct aio_ctx* next; unsigned refs, running; uint32_t pid; uint64_t ring, bytes; uint32_t nr, requested, inflight, tail;
    struct aio_poll* polls; bool dead;       /* refs: the list, calls that use it; running: operations in progress (io_destroy waits for them) */
};
static struct aio_ctx* contexts;
static uint32_t reserved_events;

#define sys inner_call   /* iouring.c */
static struct aio_ctx* lookup(uint64_t id) {
    for (struct aio_ctx* c = contexts; c; c = c->next) if (c->ring == id && c->pid == task_pid()) return c;
    return NULL;
}
static struct aio_ctx* context_get(uint64_t id) { struct aio_ctx* c = lookup(id); if (c) c->refs++; return c; }
static void context_put(struct aio_ctx* c) { if (!--c->refs) kfree(c, sizeof(*c)); }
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
static void poll_free(struct aio_poll* p) {   /* off the context's list already: the last reference of a file closes it, which may sleep */
    if (p->hook.linked) event_hook_remove(&p->hook);
    fd_unpin(p->file); if (p->resfd) fd_unpin(p->resfd);
    kfree(p, sizeof(*p));
}
static void poll_scan(struct aio_ctx* c) {
    struct aio_poll* over = NULL;
    for (struct aio_poll** link = &c->polls; *link;) {
        struct aio_poll* p = *link; uint32_t ready = 0;
        if (p->seen != p->hook.fired) { p->seen = p->hook.fired; ready = fd_ready(p->file) & (p->events | 0x18); }
        if (!ready) { link = &p->next; continue; }
        post(c, p->data, p->iocb, ready, p->resfd);
        *link = p->next; p->next = over; over = p;
    }
    while (over) { struct aio_poll* p = over; over = p->next; poll_free(p); }
}
/* io_destroy, exec, exit. The caller holds a reference or is the last user (its process is gone). */
static void context_kill(struct aio_ctx* c) {
    for (struct aio_ctx** link = &contexts; *link; link = &(*link)->next) if (*link == c) { *link = c->next; break; }
    c->dead = true; reserved_events -= c->requested; task_wake_channel(c);
    while (c->polls) { struct aio_poll* p = c->polls; c->polls = p->next; poll_free(p); }
}
static int64_t setup(uint32_t nr_events, uint64_t address) {
    uint64_t current_id; if (!accessible(address, 8, true) || copy_from_user(&current_id, (const void*)address, 8)) return -14;
    if (current_id || !nr_events || nr_events > MAX_EVENTS) return -22;
    if (reserved_events + nr_events > MAX_EVENTS) return -11;
    uint64_t bytes = (32 + ((uint64_t)nr_events + 1) * 32 + 4095) & ~4095ULL;
    struct aio_ctx* c = kalloc(sizeof(*c)); if (!c) return -12;
    uint64_t ring = native_scratch_map(bytes); if ((int64_t)ring < 0) { kfree(c, sizeof(*c)); return (int64_t)ring; }
    c->refs = 1; c->ring = ring; c->bytes = bytes; c->nr = (uint32_t)((bytes - 32) / 32); c->requested = nr_events; c->pid = task_pid();
    uint32_t header[8] = {0, c->nr, 0, 0, RING_MAGIC, 1, 0, 32};   /* id, nr, head, tail, magic, compat, incompat, header_length */
    if (copy_to_user((void*)ring, header, 32) || uput64(address, ring)) { native_scratch_unmap(ring, bytes); kfree(c, sizeof(*c)); return -14; }
    reserved_events += nr_events; c->next = contexts; contexts = c;
    return 0;
}
static int64_t submit_iocb(struct aio_ctx* c, uint64_t iocb_address, struct open_file** files) {
    uint8_t iocb[64]; if (copy_from_user(iocb, (const void*)iocb_address, 64)) return -14;
    uint64_t data, buf, nbytes, reserved2; int64_t offset; uint32_t key, fildes, flags, resfd; int32_t rw_flags; uint16_t opcode;
    memcpy(&data, iocb, 8); memcpy(&key, iocb + 8, 4); memcpy(&rw_flags, iocb + 12, 4); memcpy(&opcode, iocb + 16, 2);
    memcpy(&fildes, iocb + 20, 4); memcpy(&buf, iocb + 24, 8); memcpy(&nbytes, iocb + 32, 8); memcpy(&offset, iocb + 40, 8);
    memcpy(&reserved2, iocb + 48, 8); memcpy(&flags, iocb + 56, 4); memcpy(&resfd, iocb + 60, 4);
    if (reserved2 || key) return -22;
    if (flags & ~3U) return -22;   /* IOCB_FLAG_RESFD | IOCB_FLAG_IOPRIO */
    if ((int64_t)nbytes < 0 || (opcode <= 1 && (nbytes > 0x7FFFFFFFFFFFFFFFULL))) return -22;
    struct open_file* event_file = NULL;   /* (both kept by the caller, submit_one) */
    if (flags & 1) { event_file = files[1] = fd_peek(resfd); if (!event_file) return -9; fd_pin(event_file); if (!fd_counter(event_file)) return -22; }
    struct open_file* f = files[0] = fd_peek(fildes); if (!f) return -9;
    fd_pin(f);
    if (ring_used(c) + c->inflight + 1 >= c->nr) return -11;
    int64_t res;
    switch (opcode) {
    case 0: case 1: case 7: case 8: {   /* PREAD, PWRITE, PREADV, PWRITEV */
        bool write = opcode == 1 || opcode == 8, vector = opcode >= 7;
        uint64_t status = fd_status_flags(f);
        if (write ? !(status & 3) : (status & 3) == 1) return -9;
        if (rw_flags & ~0x1F) return -95;
        bool stream = fd_pollable(f);
        c->inflight++; c->running++;   /* its event has a place in the ring: other threads submit while the call sleeps */
        /* abi3b: RWF_NOWAIT on a stream (pipe, socket): EAGAIN instead of blocking io_submit (Linux FMODE_NOWAIT; LTP io_submit04) */
        bool nowait = stream && (rw_flags & 8); uint64_t saved = nowait ? fd_flags_exchange(f, status | 0x800) : 0;
        if (vector) res = rw_flags || !stream ? sys(write ? 328 : 327, fildes, buf, nbytes, stream ? ~0ULL : (uint64_t)offset, 0, (uint32_t)rw_flags) : sys(write ? 20 : 19, fildes, buf, nbytes, 0, 0, 0);
        else res = stream ? sys(write ? 1 : 0, fildes, buf, nbytes, 0, 0, 0) : sys(write ? 18 : 17, fildes, buf, nbytes, (uint64_t)offset, 0, 0);
        if (nowait) fd_flags_exchange(f, (fd_status_flags(f) & ~0x800ULL) | (saved & 0x800));
        break;
    }
    case 2: case 3:   /* FSYNC, FDSYNC */
        c->inflight++; c->running++; res = sys(opcode == 2 ? 74 : 75, fildes, 0, 0, 0, 0, 0); break;
    case 5: {   /* POLL: aio_buf holds the events */
        if (offset || nbytes || rw_flags || (buf >> 32)) return -22;
        uint32_t ready = fd_ready(f) & ((uint32_t)buf | 0x18);
        if (ready) { c->inflight++; c->running++; res = ready; break; }
        struct aio_poll* p = kalloc(sizeof(*p)); if (!p) return -12;
        p->data = data; p->iocb = iocb_address; p->events = (uint32_t)buf; p->file = f; fd_pin(f);
        if (event_file) { p->resfd = event_file; fd_pin(event_file); }
        event_hook_add(&p->hook, fd_event_source(f), c); p->seen = p->hook.fired;
        p->next = c->polls; c->polls = p; c->inflight++;
        return 0;
    }
    default: return -22;
    }
    c->running--;
    if (c->dead) task_wake_channel(c); else post(c, data, iocb_address, res, event_file);   /* destroyed meanwhile: its ring is gone */
    return 0;
}
static int64_t submit_one(struct aio_ctx* c, uint64_t iocb_address) {
    struct open_file* files[2] = {NULL, NULL}; int64_t res = submit_iocb(c, iocb_address, files);
    if (files[0]) fd_unpin(files[0]);
    if (files[1]) fd_unpin(files[1]);
    return res;
}
static int64_t submit_call(uint64_t id, int64_t count, uint64_t list) {
    if (count < 0) return -22;
    if (count > MAX_EVENTS) count = MAX_EVENTS;
    if (count && !accessible(list, (uint64_t)count * 8, false)) return lookup(id) ? -14 : -22;
    struct aio_ctx* c = context_get(id); if (!c) return -22;
    poll_scan(c);
    int64_t done = 0, e = 0;
    for (; done < count && !e; done += !e) {
        uint64_t iocb;
        if (c->dead) e = -22;
        else if (copy_from_user(&iocb, (const void*)(list + (uint64_t)done * 8), 8)) e = -14;
        else e = submit_one(c, iocb);
    }
    context_put(c); return done ? done : e;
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
    int64_t got = 0, result; c->refs++;
    for (;;) {
        poll_scan(c);
        if (c->dead) { result = got ? got : -22; break; }
        uint32_t head = ring_head(c); result = 0;
        while (got < nr && head != c->tail) {
            int64_t event[4]; copy_from_user(event, (const void*)(c->ring + 32 + (uint64_t)head * 32), 32);
            if (copy_to_user((void*)(events + (uint64_t)got * 32), event, 32)) { result = -14; break; }
            head = (head + 1) % c->nr; got++;
        }
        if (result) { if (got) result = got; break; }
        uput32(c->ring + 8, head);
        if (got >= min_nr || poll_only) { result = got; break; }
        int e = deadline ? task_wait_until(c, deadline) : task_wait_channel(c);
        if (c->dead) continue;
        if (e == -110) { poll_scan(c); if (c->dead || ring_head(c) != c->tail) continue; }
        if (e) { result = got || e == -110 ? got : e; break; }
    }
    context_put(c); return result;
}
static int64_t cancel_call(uint64_t id, uint64_t iocb, uint64_t result) {
    (void)result;
    uint64_t data; if (copy_from_user(&data, (const void*)iocb, 8)) return -14;   /* the iocb is read before the context (Linux) */
    struct aio_ctx* c = lookup(id); if (!c) return -22;
    for (struct aio_poll** link = &c->polls; *link; link = &(*link)->next) if ((*link)->iocb == iocb && (*link)->data == data) {
        struct aio_poll* p = *link; *link = p->next;
        post(c, p->data, p->iocb, -4, p->resfd); poll_free(p); return -115;   /* EINPROGRESS: the event is in the ring */
    }
    return -22;
}
static int64_t destroy_call(uint64_t id) {
    struct aio_ctx* c = context_get(id); if (!c) return -22;
    context_kill(c);
    while (c->running && !task_wait_channel_killable(c)) ;   /* Linux: what cannot be cancelled ends first, it may still use the program's buffers */
    native_scratch_unmap(c->ring, c->bytes);
    context_put(c); context_put(c); return 0;   /* this call's reference, the list's */
}
void aio_exit(uint32_t pid) {   /* exec / exit: the old image's contexts (their rings went or go with the address space) */
    for (struct aio_ctx* c = contexts; c;) {
        if (c->pid != pid) { c = c->next; continue; }
        context_kill(c); context_put(c); c = contexts;   /* closing a file may sleep: from the start again */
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
