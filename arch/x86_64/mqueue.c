/* POSIX message queues (kabi3, wave 3): mq_open (240), mq_unlink (241), mq_timedsend (242), mq_timedreceive (243),
 * mq_notify (244), mq_getsetattr (245), as Linux ipc/mqueue.c.
 * - Queues live per IPC namespace (namespaces.c slots); a namespace's names go with it (mqueue_namespace_gone), open
 *   descriptors keep their queue. The mqueue filesystem is /dev/mqueue (device.c lists, stats and opens its names,
 *   kernel.c opens/unlinks them): mode 01777 directory, entries S_IFREG with the queue's mode, size 80; read(2) of a
 *   queue gives Linux's "QSIZE:... NOTIFY:... SIGNO:... NOTIFY_PID:..." line; poll/epoll POLLIN/POLLOUT.
 * - Limits (/proc/sys/fs/mqueue, per namespace): queues_max 256 (ENOSPC, CAP_SYS_RESOURCE exempt), msg_max 10 and
 *   msgsize_max 8192 (EINVAL above them without CAP_SYS_RESOURCE; hard 65536 / 16 MiB), msg_default/msgsize_default
 *   for mq_open without attributes; RLIMIT_MSGQUEUE per real user (Linux's mq_bytes formula: EMFILE).
 * - Messages: highest priority first, FIFO within a priority; mq_timedsend/receive block (CLOCK_REALTIME absolute
 *   timeouts, ETIMEDOUT; EINTR) unless O_NONBLOCK (EAGAIN); EMSGSIZE, EBADF for the wrong access mode.
 * - mq_notify: SIGEV_NONE, SIGEV_SIGNAL (si_code SI_MESGQ, si_value, the sender's pid/uid), SIGEV_THREAD (glibc: the
 *   32-byte cookie is sent to its netlink socket, NOTIFY_WOKENUP / NOTIFY_REMOVED); one registration per queue (EBUSY),
 *   fired when a message arrives on an empty queue with no blocked receiver, then removed; mq_notify(NULL), closing
 *   a descriptor in the registering process, its exec and its end remove it (mqueue_process_gone: the process number
 *   in notify_pid never outlives its process).
 * Locking: the big kernel lock. */
#include "native.h"
#include "uaccess.h"
#include "../../kernel/string.h"

#define NSEC 1000000000ULL
#define MQ_PRIO_MAX 32768
#define NS_SLOTS 256
struct mq_msg { struct mq_msg* next; uint32_t priority; uint32_t size; uint8_t data[]; };
struct mqueue {
    struct mqueue* next; uint32_t id, ns; bool linked; unsigned refs;
    char name[256];
    uint32_t mode, uid, gid, charge_uid; uint64_t charge; int64_t atime, mtime, ctime;
    int64_t maxmsg, msgsize, curmsgs; uint64_t qbytes;
    struct mq_msg* head; unsigned receivers, senders;
    uint32_t notify_pid; uint64_t notify_exec; /* task_exec_id of the program that asked */ int notify_kind; uint32_t signo; uint64_t sigval; struct open_file* nl; uint8_t cookie[32];
};
struct mq_limits { bool set; int64_t queues_max, msg_max, msgsize_max, msg_default, msgsize_default; unsigned queues; };
static struct mq_limits limits[NS_SLOTS];
static struct mqueue* queues;
static uint32_t next_id = 1;
static const struct object_operations mq_operations;
unsigned filesystem_umask(void);
int netlink_send_raw(struct open_file* description, const void* data, unsigned size);   /* netlink.c */

static uint32_t current_ns(void) { uint32_t* slot = task_nsobj_slot(NSOBJ_IPC); return slot && *slot < NS_SLOTS ? *slot : 0; }
static struct mq_limits* ns_limits(uint32_t ns) {
    struct mq_limits* l = &limits[ns < NS_SLOTS ? ns : 0];
    if (!l->set) { l->set = true; l->queues_max = 256; l->msg_max = 10; l->msgsize_max = 8192; l->msg_default = 10; l->msgsize_default = 8192; l->queues = 0; }
    return l;
}
static bool capable(unsigned cap) { return credentials_capable(credentials_current(), NULL, cap); }
static int64_t realtime_seconds(void) { return (int64_t)(native_realtime_ns() / NSEC); }
static struct mqueue* find(uint32_t ns, const char* name) {
    for (struct mqueue* q = queues; q; q = q->next) if (q->linked && q->ns == ns && !strcmp(q->name, name)) return q;
    return NULL;
}
/* RLIMIT_MSGQUEUE accounting (Linux mqueue_get_inode: msg_msg 48 bytes, tree node 48 per priority up to maxmsg). */
static uint64_t queue_bytes(int64_t maxmsg, int64_t msgsize) {
    uint64_t nodes = (uint64_t)(maxmsg < MQ_PRIO_MAX ? maxmsg : MQ_PRIO_MAX);
    return (uint64_t)maxmsg * 48 + nodes * 48 + (uint64_t)maxmsg * (uint64_t)msgsize;
}
static uint64_t charged[64]; static uint32_t charged_uid[64];
static uint64_t* user_charge(uint32_t uid) {
    for (unsigned i = 0; i < 64; i++) if (charged_uid[i] == uid && charged[i]) return &charged[i];
    for (unsigned i = 0; i < 64; i++) if (!charged[i]) { charged_uid[i] = uid; return &charged[i]; }
    return NULL;
}
static void queue_free(struct mqueue* q) {
    for (struct mqueue** link = &queues; *link; link = &(*link)->next) if (*link == q) { *link = q->next; break; }
    while (q->head) { struct mq_msg* m = q->head; q->head = m->next; kfree(m, sizeof(*m) + m->size); }
    if (q->charge) { uint64_t* c = user_charge(q->charge_uid); if (c) *c -= q->charge < *c ? q->charge : *c; }
    struct open_file* nl = q->nl; kfree(q, sizeof(*q));
    if (nl) fd_unpin(nl);   /* last: closing a socket can sleep, and nobody may find the queue meanwhile */
}
static void queue_put(struct mqueue* q) { if (!--q->refs) queue_free(q); }
static void unlink_queue(struct mqueue* q) {
    if (!q->linked) return;
    q->linked = false; struct mq_limits* l = ns_limits(q->ns); if (l->queues) l->queues--;
    queue_put(q);
}
static void changed(struct mqueue* q, uint32_t events) { task_wake_channel(q); event_source_changed(q, events); }

/* ---- notification ---- */
static void notify_remove(struct mqueue* q, bool tell) {   /* the caller holds the queue: fd_unpin can sleep */
    struct open_file* nl = q->nl; if (!q->notify_pid) return;
    q->notify_pid = 0; q->nl = NULL;
    if (!nl) return;
    if (tell) { q->cookie[31] = 2; netlink_send_raw(nl, q->cookie, 32); }   /* NOTIFY_REMOVED */
    fd_unpin(nl);
}
/* The end of a process, or its exec (process.c): its registrations go. The next process with this number never gets them. */
void mqueue_process_gone(uint32_t pid) {
    for (bool again = true; again;) {
        again = false;
        for (struct mqueue* q = queues; q; q = q->next) if (q->notify_pid == pid) { q->refs++; notify_remove(q, false); queue_put(q); again = true; break; }
    }
}
static void notify_fire(struct mqueue* q) {
    if (!q->notify_pid || q->receivers) return;
    if (q->notify_kind == 0) {   /* SIGEV_SIGNAL: struct siginfo with SI_MESGQ */
        uint8_t info[128] = {0}; int32_t v[4] = {(int32_t)q->signo, 0, -3, 0};
        memcpy(info, v, 12);
        uint32_t pid = task_visible_pid(task_pid()), uid = credentials_id(credentials_current(), false, 0);
        memcpy(info + 16, &pid, 4); memcpy(info + 20, &uid, 4); memcpy(info + 24, &q->sigval, 8);
        uint32_t target = q->notify_pid; q->notify_pid = 0;
        /* kernel-sent: no kill(2) permission check, but only for the program that asked - not for what it has executed since,
         * nor a later process with its number while a child keeps the queue open (Linux __do_notify: self_exec_id) */
        if (task_exec_id(target) == q->notify_exec) task_queue_info(target, 0, info, NULL);
        return;
    }
    if (q->notify_kind == 2 && q->nl) { q->cookie[31] = 1; netlink_send_raw(q->nl, q->cookie, 32); }   /* NOTIFY_WOKENUP */
    notify_remove(q, false);
}

/* ---- descriptors ---- */
static struct mqueue* queue_of(struct open_file* f) { return fd_object(f, &mq_operations); }
static unsigned status_text(struct mqueue* q, char* out, unsigned capacity) {
    return kfmt(out, capacity, 0, "QSIZE:%-10llu NOTIFY:%-5d SIGNO:%-5d NOTIFY_PID:%-6d\n", (unsigned long long)q->qbytes,
                q->notify_pid ? q->notify_kind : 0, q->notify_pid && q->notify_kind == 0 ? (int)q->signo : 0,
                q->notify_pid ? (int)task_visible_pid(q->notify_pid) : 0);
}
static int64_t mq_io(void* object, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, uint64_t flags) {
    (void)flags;
    if (write) return -22;
    char text[128]; unsigned n = status_text(object, text, sizeof(text));
    if (total > n) total = n;
    if (!iov_access(vectors, count, 0, total, true)) return -14;
    iov_copy(vectors, count, 0, (uint8_t*)text, (unsigned)total, false); return (int64_t)total;
}
static int mq_ioctl(void* object, uint64_t command, uint64_t argument, uint64_t flags) { (void)object; (void)command; (void)argument; (void)flags; return -25; }
static uint32_t mq_ready(void* object) {
    struct mqueue* q = object; return (q->curmsgs ? 1u : 0) | (q->curmsgs < q->maxmsg ? 4u : 0);
}
static void* mq_source(void* object) { return object; }
static void mq_release(void* object) {
    struct mqueue* q = object;
    if (q->notify_pid == task_pid()) notify_remove(q, true);   /* Linux mqueue_flush_file */
    queue_put(q);
}
static void mq_stat(void* object, struct linux_stat* stat) {
    struct mqueue* q = object;
    memset(stat, 0, sizeof(*stat)); stat->dev = 0x13; stat->ino = 0x1000 + q->id; stat->nlink = q->linked ? 1 : 0;
    stat->mode = 0100000 | (q->mode & 07777); stat->uid = credentials_visible_id(q->uid, false); stat->gid = credentials_visible_id(q->gid, true);
    stat->size = 80; stat->block_size = 4096; stat->atime = q->atime; stat->mtime = q->mtime; stat->ctime = q->ctime;
}
static const struct object_operations mq_operations = {mq_io, mq_ioctl, mq_ready, mq_source, mq_release, mq_stat};
static bool permitted(struct mqueue* q, uint64_t flags) {
    unsigned want = (flags & 3) == 0 ? 4 : (flags & 3) == 1 ? 2 : 6;
    struct credentials* c = credentials_current();
    uint32_t uid = credentials_kernel_id(c, false, 3), gid = credentials_kernel_id(c, true, 3);   /* fsuid / fsgid */
    unsigned bits = uid == q->uid ? (q->mode >> 6) & 7 : (gid == q->gid || credentials_in_group(c, q->gid, false)) ? (q->mode >> 3) & 7 : q->mode & 7;
    if ((bits & want) == want) return true;
    return capable(1) && ((want & 1) == 0);   /* CAP_DAC_OVERRIDE */
}
static int open_descriptor(struct mqueue* q, uint64_t flags) {
    char path[300] = "/dev/mqueue/"; strcat(path, q->name);
    q->refs++;
    int fd = fd_create_object(&mq_operations, q, (flags & 3) | (flags & (0x800 | 0x80000)), path);
    if (fd < 0) q->refs--;
    return fd;
}
static int name_check(const char* name) {
    if (!name[0]) return -2;
    if (strlen(name) > 255) return -36;
    for (const char* p = name; *p; p++) if (*p == '/') return -13;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return -1;
    return 0;
}
static int do_open(const char* name, uint64_t flags, uint32_t mode, uint64_t attr, bool attr_kernel, const int64_t* kattr) {
    int error = name_check(name); if (error) return error;
    if ((flags & 3) == 3) return -22;
    uint32_t ns = current_ns(); struct mqueue* q = find(ns, name);
    if (q) {
        if ((flags & 0xC0) == 0xC0) return -17;
        if (!permitted(q, flags)) return -13;
        return open_descriptor(q, flags);
    }
    if (!(flags & 0x40)) return -2;
    struct mq_limits* l = ns_limits(ns);
    int64_t maxmsg = l->msg_default < l->msg_max ? l->msg_default : l->msg_max, msgsize = l->msgsize_default < l->msgsize_max ? l->msgsize_default : l->msgsize_max;
    if (attr || attr_kernel) {
        int64_t a[4];
        if (attr_kernel) memcpy(a, kattr, sizeof(a));
        else if (!accessible(attr, 32, false) || copy_from_user(a, (const void*)attr, 32)) return -14;
        if (a[1] <= 0 || a[2] <= 0) return -22;
        if (!capable(24)) { if (a[1] > l->msg_max || a[2] > l->msgsize_max) return -22; }   /* CAP_SYS_RESOURCE */
        else if (a[1] > 65536 || a[2] > (1 << 24)) return -22;
        maxmsg = a[1]; msgsize = a[2];
    }
    if (l->queues >= l->queues_max && !capable(24)) return -28;   /* ENOSPC (mq_open(3), LTP mq_open01) */
    uint64_t bytes = queue_bytes(maxmsg, msgsize); struct credentials* c = credentials_current();
    uint32_t ruid = credentials_kernel_id(c, false, 0); uint64_t* used = user_charge(ruid);
    uint64_t limit = task_rlimit_soft(12);   /* RLIMIT_MSGQUEUE */
    if (!used) return -12;
    if (limit != ~0ULL && (*used + bytes > limit || *used + bytes < *used)) return -24;
    q = kalloc(sizeof(*q)); if (!q) return -12;
    for (struct mqueue* other = queues; other;) {   /* numbers wrap (DEVICE_MQUEUE + id stays positive): never one in use */
        if (other->id != next_id) other = other->next; else { next_id = next_id < 0xFFFFFFF ? next_id + 1 : 1; other = queues; }
    }
    strcpy(q->name, name); q->ns = ns; q->id = next_id; next_id = next_id < 0xFFFFFFF ? next_id + 1 : 1; q->linked = true; q->refs = 1;
    q->mode = mode & 07777 & ~filesystem_umask(); q->uid = credentials_kernel_id(c, false, 3); q->gid = credentials_kernel_id(c, true, 3);
    q->atime = q->mtime = q->ctime = realtime_seconds(); q->maxmsg = maxmsg; q->msgsize = msgsize;
    q->charge_uid = ruid; q->charge = bytes; *used += bytes;
    q->next = queues; queues = q; l->queues++;
    int fd = open_descriptor(q, flags);
    if (fd < 0) unlink_queue(q);
    return fd;
}
/* /dev/mqueue (device.c, kernel.c) */
bool mqueue_path(const char* path) { return !strncmp(path, "/dev/mqueue/", 12) && path[12]; }
int mqueue_lookup(const char* name) { struct mqueue* q = find(current_ns(), name); return q ? (int)(DEVICE_MQUEUE + q->id) : -1; }
static struct mqueue* by_device(unsigned device) {
    for (struct mqueue* q = queues; q; q = q->next) if (q->linked && DEVICE_MQUEUE + q->id == device) return q;
    return NULL;
}
void mqueue_device_stat(unsigned device, struct linux_stat* stat) {
    struct mqueue* q = by_device(device);
    if (q) { mq_stat(q, stat); return; }
    memset(stat, 0, sizeof(*stat)); stat->mode = 0100000;
}
int mqueue_directory(uint64_t position, struct directory_item* item) {
    uint32_t ns = current_ns(); uint64_t index = 0;
    for (struct mqueue* q = queues; q; q = q->next) {
        if (!q->linked || q->ns != ns) continue;
        if (index++ != position) continue;
        item->inode = 0x1000 + q->id; item->type = 8; item->next = position + 3; strcpy(item->name, q->name); return 1;
    }
    return 0;
}
int mqueue_open_path(const char* path, uint64_t flags, uint32_t mode, uint32_t umask) {
    (void)umask;
    if (flags & 0x10000) return -20;
    return do_open(path + 12, flags, mode, 0, false, NULL);
}
int mqueue_unlink_path(const char* path) {
    struct mqueue* q = find(current_ns(), path + 12); if (!q) return -2;
    struct credentials* c = credentials_current();   /* the directory is 01777: the owner, or CAP_FOWNER */
    if (credentials_kernel_id(c, false, 3) != q->uid && !capable(3)) return -13;
    unlink_queue(q); return 0;
}
void mqueue_namespace_gone(uint32_t slot) {
    for (bool again = true; again;) {
        again = false;
        for (struct mqueue* q = queues; q; q = q->next) if (q->linked && q->ns == slot) { unlink_queue(q); again = true; break; }
    }
    if (slot < NS_SLOTS) limits[slot].set = false;
}
unsigned mqueue_objects(void) { unsigned n = 0; for (struct mqueue* q = queues; q; q = q->next) n++; return n; }

/* ---- send / receive ---- */
static int timeout_deadline(uint64_t address, uint64_t* deadline) {   /* absolute CLOCK_REALTIME -> monotonic */
    *deadline = 0; if (!address) return 0;
    int64_t ts[2]; if (!accessible(address, 16, false) || copy_from_user(ts, (const void*)address, 16)) return -14;
    if (ts[1] < 0 || ts[1] >= (int64_t)NSEC || ts[0] < 0) return -22;
    uint64_t target = (uint64_t)ts[0] > ~0ULL / NSEC - 1 ? ~0ULL : (uint64_t)ts[0] * NSEC + (uint64_t)ts[1];
    uint64_t now = native_realtime_ns(), mono = native_clock_ns();
    *deadline = target <= now ? 1 : target - now > ~0ULL - mono ? ~0ULL : mono + (target - now);
    return 0;
}
static int64_t timedsend(uint64_t fd, uint64_t address, uint64_t length, uint32_t priority, uint64_t timeout) {
    uint64_t deadline; int error = timeout_deadline(timeout, &deadline); if (error) return error;
    if (priority >= MQ_PRIO_MAX) return -22;
    struct open_file* f = fd_lookup(fd); struct mqueue* q = f ? queue_of(f) : NULL;
    if (!q) return -9;
    uint64_t status = fd_status_flags(f); if ((status & 3) == 0) return -9;
    if (length > (uint64_t)q->msgsize) return -90;
    struct mq_msg* m = kalloc(sizeof(*m) + length); if (!m) return -12;
    m->priority = priority; m->size = (uint32_t)length;
    if (length && (!accessible(address, length, false) || copy_from_user(m->data, (const void*)address, length))) { kfree(m, sizeof(*m) + length); return -14; }
    fd_pin(f); q->refs++;
    while (q->curmsgs >= q->maxmsg) {
        if (status & 0x800) { error = -11; break; }
        if (deadline == 1) { error = -110; break; }
        q->senders++; error = deadline ? task_wait_until(q, deadline) : task_wait_channel(q); q->senders--;
        if (error) break;
        status = fd_status_flags(f);
    }
    if (!error) {
        struct mq_msg** link = &q->head;
        while (*link && (*link)->priority >= priority) link = &(*link)->next;
        m->next = *link; *link = m; m = NULL;
        bool was_empty = q->curmsgs == 0; q->curmsgs++; q->qbytes += length;
        q->mtime = q->ctime = realtime_seconds();
        if (was_empty) notify_fire(q);
        changed(q, 1);
    }
    if (m) kfree(m, sizeof(*m) + length);
    queue_put(q); fd_unpin(f);
    return error;
}
static int64_t timedreceive(uint64_t fd, uint64_t address, uint64_t length, uint64_t priority_address, uint64_t timeout) {
    uint64_t deadline; int error = timeout_deadline(timeout, &deadline); if (error) return error;
    struct open_file* f = fd_lookup(fd); struct mqueue* q = f ? queue_of(f) : NULL;
    if (!q) return -9;
    uint64_t status = fd_status_flags(f); if ((status & 3) == 1) return -9;
    if (length < (uint64_t)q->msgsize) return -90;
    fd_pin(f); q->refs++;
    int64_t result = 0;
    while (!q->curmsgs) {
        if (status & 0x800) { result = -11; break; }
        if (deadline == 1) { result = -110; break; }
        q->receivers++; error = deadline ? task_wait_until(q, deadline) : task_wait_channel(q); q->receivers--;
        if (error) { result = error; break; }
        status = fd_status_flags(f);
    }
    if (!result) {
        struct mq_msg* m = q->head;   /* leaves the queue once it has arrived: a bad address loses nothing */
        if ((m->size && !accessible(address, m->size, true)) || (priority_address && !accessible(priority_address, 4, true)) ||
            (m->size && copy_to_user((void*)address, m->data, m->size)) || (priority_address && uput32(priority_address, m->priority))) result = -14;
        else {
            q->head = m->next; q->curmsgs--; q->qbytes -= m->size; result = m->size;
            q->atime = q->ctime = realtime_seconds();
            kfree(m, sizeof(*m) + m->size); changed(q, 4);
        }
    }
    queue_put(q); fd_unpin(f);
    return result;
}
static int64_t notify_call(uint64_t fd, uint64_t address) {
    struct open_file* f = fd_lookup(fd); struct mqueue* q = f ? queue_of(f) : NULL;
    uint8_t ev[64]; int32_t signo = 0, kind = 0; uint64_t value = 0;
    if (address) {   /* struct sigevent: sigev_value, sigev_signo, sigev_notify, ... */
        if (!accessible(address, 64, false) || copy_from_user(ev, (const void*)address, 64)) return -14;
        memcpy(&value, ev, 8); memcpy(&signo, ev + 8, 4); memcpy(&kind, ev + 12, 4);
        if (kind != 0 && kind != 1 && kind != 2) return -22;
        if (kind == 0 && (signo <= 0 || signo > 64)) return -22;
    }
    if (!q) return -9;
    if (!address) { if (q->notify_pid == task_pid()) notify_remove(q, false); return 0; }
    if (q->notify_pid && !task_exec_id(q->notify_pid)) notify_remove(q, true);   /* the process is gone, a child has kept the queue open */
    if (q->notify_pid) return -16;
    if (kind == 2) {   /* SIGEV_THREAD: glibc's netlink socket and 32-byte cookie */
        struct open_file* nl = fd_lookup((uint64_t)(int64_t)signo); if (!nl) return -9;
        uint8_t cookie[32]; if (!accessible(value, 32, false) || copy_from_user(cookie, (const void*)value, 32)) return -14;
        if (netlink_send_raw(nl, NULL, 0) < 0) return -9;   /* not a netlink socket */
        fd_pin(nl); q->nl = nl; memcpy(q->cookie, cookie, 32);
    }
    q->notify_pid = task_pid(); q->notify_exec = task_exec_id(q->notify_pid); q->notify_kind = kind; q->signo = (uint32_t)signo; q->sigval = value;
    return 0;
}
static int64_t getsetattr(uint64_t fd, uint64_t new_address, uint64_t old_address) {
    int64_t next[4] = {0};
    if (new_address) {
        if (!accessible(new_address, 32, false) || copy_from_user(next, (const void*)new_address, 32)) return -14;
        if (next[0] & ~0x800LL) return -22;
    }
    struct open_file* f = fd_lookup(fd); struct mqueue* q = f ? queue_of(f) : NULL;
    if (!q) return -9;
    if (old_address) {
        int64_t old[8] = {(int64_t)(fd_status_flags(f) & 0x800), q->maxmsg, q->msgsize, q->curmsgs, 0, 0, 0, 0};
        if (!accessible(old_address, 64, true) || copy_to_user((void*)old_address, old, 64)) return -14;
    }
    if (new_address) fd_flags_exchange(f, (fd_status_flags(f) & ~0x800ULL) | (uint64_t)(next[0] & 0x800));
    return 0;
}
int64_t mqueue_call(struct registers* r) {
    switch (r->rax) {
    case 240: {
        char name[300]; int64_t n = strncpy_from_user(name, r->rdi, sizeof(name));
        if (n < 0) return n;
        if (n >= (int64_t)sizeof(name)) return -36;
        return do_open(name, (uint32_t)r->rsi, (uint32_t)r->rdx, r->r10, false, NULL);
    }
    case 241: {
        char name[300]; int64_t n = strncpy_from_user(name, r->rdi, sizeof(name));
        if (n < 0) return n;
        if (n >= (int64_t)sizeof(name)) return -36;
        int error = name_check(name); if (error) return error;
        struct mqueue* q = find(current_ns(), name); if (!q) return -2;
        struct credentials* c = credentials_current();
        if (credentials_kernel_id(c, false, 3) != q->uid && !capable(3)) return -13;
        unlink_queue(q); return 0;
    }
    case 242: return timedsend((uint32_t)r->rdi, r->rsi, r->rdx, (uint32_t)r->r10, r->r8);
    case 243: return timedreceive((uint32_t)r->rdi, r->rsi, r->rdx, r->r10, r->r8);
    case 244: return notify_call((uint32_t)r->rdi, r->rsi);
    case 245: return getsetattr((uint32_t)r->rdi, r->rsi, r->rdx);
    }
    return -38;
}

/* ---- /proc/sys/fs/mqueue ---- */
static const char* const sysctl_names[] = {"sys/fs/mqueue/queues_max", "sys/fs/mqueue/msg_max", "sys/fs/mqueue/msgsize_max",
                                           "sys/fs/mqueue/msg_default", "sys/fs/mqueue/msgsize_default"};
static int sysctl_index(const char* name) { for (int i = 0; i < 5; i++) if (!strcmp(name, sysctl_names[i])) return i; return -1; }
uint32_t mqueue_proc_mode(const char* name) { return sysctl_index(name) >= 0 ? 0100644 : 0; }
int mqueue_proc_text(const char* name, char* out, unsigned capacity) {
    int i = sysctl_index(name); if (i < 0) return -2;
    struct mq_limits* l = ns_limits(current_ns());
    int64_t values[5] = {l->queues_max, l->msg_max, l->msgsize_max, l->msg_default, l->msgsize_default};
    return (int)kfmt(out, capacity, 0, "%lld\n", (long long)values[i]);
}
int64_t mqueue_sysctl_write(const char* name, const char* text) {
    int i = sysctl_index(name); if (i < 0) return -2;
    if (!capable(21) && !capable(24)) return -1;
    int64_t v = 0; const char* p = text;
    if (*p < '0' || *p > '9') return -22;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p++ - '0'); if (v > 0x7FFFFFFF) return -22; }
    while (*p == ' ' || *p == '\n') p++;
    if (*p) return -22;
    struct mq_limits* l = ns_limits(current_ns());
    switch (i) {   /* Linux ranges: msg 1..65536, msgsize 128..16 MiB */
    case 0: l->queues_max = v; break;
    case 1: if (v < 1 || v > 65536) return -22; l->msg_max = v; break;
    case 2: if (v < 128 || v > (1 << 24)) return -22; l->msgsize_max = v; break;
    case 3: if (v < 1 || v > 65536) return -22; l->msg_default = v; break;
    case 4: if (v < 128 || v > (1 << 24)) return -22; l->msgsize_default = v; break;
    }
    return 0;
}
