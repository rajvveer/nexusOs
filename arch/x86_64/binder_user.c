/* Binder IPC campaign (tests/test_x64_binder.py): /bin/binder64 drives /dev/binder the way Android's libbinder,
 * servicemanager and services do, built against the Linux UAPI header (linux/android/binder.h), so the kernel's
 * constants and layouts are checked independently of binder.c.
 *
 * Three processes: a context manager ("sm", like servicemanager: BINDER_SET_CONTEXT_MGR_EXT, a polled looper), an
 * "echo" service (registers a binder object with the manager, a looper that spawns a thread on BR_SPAWN_LOOPER) and
 * the client (this process). Checked: version/mmap/ioctl rules, handle 0 and the manager, object translation
 * (binder <-> handle across three processes), sender pid/euid, file descriptors both ways (O_CLOEXEC, refused by a
 * node without FLAT_BINDER_FLAG_ACCEPTS_FDS), scatter-gather buffers with a parent fixup and an fd array, nested
 * calls back into the caller's waiting thread, one-way ordering (sender pid 0), two calls served at the same time
 * by two looper threads, node reference counts (BR_INCREFS/BR_ACQUIRE/BR_RELEASE/BR_DECREFS and
 * BINDER_GET_NODE_INFO_FOR_REF), death notifications, calls to dead objects, a separate context (/dev/hwbinder),
 * BINDER_THREAD_EXIT, BINDER_GET_NODE_DEBUG_INFO and BINDER_GET_EXTENDED_ERROR. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/android/binder.h>

#define VM_SIZE ((1 << 20) - 2 * 4096)   /* libbinder BINDER_VM_SIZE */
enum { SVC_ADD = 1, SVC_GET, SVC_INFO, SVC_QUIT = 99, PING = 0x5f504e47 };
enum { ECHO = 10, GETFD, PUTFD, SG, CALLBACK, ONEWAY, GETSEQ, SLOW, STATS, DEBUGINFO, QUIT = 99, PING_BACK = 20 };
#define SERVICE_PTR 0xE000ULL
#define SERVICE_COOKIE 0xC000ULL
#define CALLBACK_PTR 0xC1ULL
#define CALLBACK_COOKIE 0xC2ULL
#define DEATH_COOKIE 0xDEAD01ULL

static const char* role = "client";
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { char m_[200]; snprintf(m_, sizeof(m_), __VA_ARGS__); \
    dprintf(2, "[64] BINDER FAIL %s line=%d errno=%d: %s\n", role, __LINE__, errno, m_); __atomic_add_fetch(&failures, 1, __ATOMIC_SEQ_CST); } } while (0)
#define REQUIRE(cond, ...) do { if (!(cond)) { CHECK(0, __VA_ARGS__); _exit(70); } } while (0)

/* ---- a binder process and per-thread state (libbinder ProcessState / IPCThreadState) ---- */
struct bproc { int fd; uint8_t* map; };
static struct bproc proc;
struct parcel { uint8_t data[1024] __attribute__((aligned(8))); size_t n; binder_size_t offs[16]; size_t no; };
struct reply { uint32_t cmd; struct binder_transaction_data tr; bool oneway; };
struct tctx {
    uint8_t out[2048] __attribute__((aligned(8))); size_t out_n;
    uint8_t in[256] __attribute__((aligned(8))); size_t in_n, in_pos;
    int (*handler)(struct tctx*, const struct binder_transaction_data*, struct parcel*);
};
static volatile int g_spawn, g_increfs, g_acquires, g_releases, g_decrefs, g_dead, g_clear, g_complete;
static volatile uint64_t g_last_release_ptr, g_last_decref_ptr, g_dead_cookie, g_clear_cookie;
static void (*g_spawn_hook)(void);
#define INC(v) __atomic_add_fetch(&(v), 1, __ATOMIC_SEQ_CST)

static void bproc_open(struct bproc* b, const char* device) {
    b->fd = open(device, O_RDWR | O_CLOEXEC); REQUIRE(b->fd >= 0, "open %s", device);
    struct binder_version version = {0};
    REQUIRE(ioctl(b->fd, BINDER_VERSION, &version) == 0 && version.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION, "BINDER_VERSION %d", version.protocol_version);
    b->map = mmap(NULL, VM_SIZE, PROT_READ, MAP_PRIVATE | MAP_NORESERVE, b->fd, 0); REQUIRE(b->map != MAP_FAILED, "mmap of the receive area");
}
static void out_raw(struct tctx* c, const void* data, size_t n) { REQUIRE(c->out_n + n <= sizeof(c->out), "command buffer full"); memcpy(c->out + c->out_n, data, n); c->out_n += n; }
static void out_u32(struct tctx* c, uint32_t v) { out_raw(c, &v, 4); }
static void out_u64(struct tctx* c, uint64_t v) { out_raw(c, &v, 8); }
static void out_txn(struct tctx* c, uint32_t cmd, uint32_t handle, uint32_t code, uint32_t flags, const struct parcel* p, binder_size_t sg_size) {
    struct binder_transaction_data_sg sg; memset(&sg, 0, sizeof(sg));
    struct binder_transaction_data* tr = &sg.transaction_data;
    tr->target.handle = handle; tr->code = code; tr->flags = flags;
    tr->data_size = p ? p->n : 0; tr->offsets_size = p ? p->no * sizeof(binder_size_t) : 0;
    tr->data.ptr.buffer = p ? (binder_uintptr_t)(uintptr_t)p->data : 0; tr->data.ptr.offsets = p ? (binder_uintptr_t)(uintptr_t)p->offs : 0;
    sg.buffers_size = sg_size;
    out_u32(c, cmd); out_raw(c, &sg, cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG ? sizeof(sg) : sizeof(*tr));
}
static int talk(struct tctx* c, bool do_read) {
    struct binder_write_read bwr; memset(&bwr, 0, sizeof(bwr));
    bwr.write_size = c->out_n; bwr.write_buffer = (binder_uintptr_t)(uintptr_t)c->out;
    if (do_read) { bwr.read_size = sizeof(c->in); bwr.read_buffer = (binder_uintptr_t)(uintptr_t)c->in; }
    int r; do { r = ioctl(proc.fd, BINDER_WRITE_READ, &bwr); } while (r < 0 && errno == EINTR);
    if (bwr.write_consumed < c->out_n) memmove(c->out, c->out + bwr.write_consumed, c->out_n - bwr.write_consumed);
    c->out_n -= bwr.write_consumed;
    c->in_n = bwr.read_consumed; c->in_pos = 0;
    return r < 0 ? -errno : 0;
}
static void in_raw(struct tctx* c, void* data, size_t n) { REQUIRE(c->in_pos + n <= c->in_n, "truncated return command"); memcpy(data, c->in + c->in_pos, n); c->in_pos += n; }
static uint32_t in_u32(struct tctx* c) { uint32_t v; in_raw(c, &v, 4); return v; }

static void dispatch(struct tctx* c, const struct binder_transaction_data* tr) {
    struct parcel reply; memset(&reply, 0, sizeof(reply));
    int handled = -1;
    if (c->handler) handled = c->handler(c, tr, &reply); else CHECK(0, "unexpected transaction code %u", tr->code);
    if (handled == 1) return;   /* the handler freed the buffer and replied itself */
    out_u32(c, BC_FREE_BUFFER); out_u64(c, tr->data.ptr.buffer);
    if (!(tr->flags & TF_ONE_WAY)) { out_txn(c, BC_REPLY, 0, 0, 0, &reply, 0); CHECK(talk(c, false) == 0, "BC_REPLY write"); }
}
/* Handles the commands of the last read; 1 when a reply (or a failure of our call) is in *rep. */
static int process(struct tctx* c, struct reply* rep) {
    int got = 0;
    while (c->in_pos < c->in_n) {
        uint32_t cmd = in_u32(c);
        switch (cmd) {
        case BR_NOOP: break;
        case BR_SPAWN_LOOPER: INC(g_spawn); if (g_spawn_hook) g_spawn_hook(); break;
        case BR_TRANSACTION_COMPLETE: INC(g_complete); if (rep && rep->oneway && !got) { rep->cmd = cmd; got = 1; } break;
        case BR_INCREFS: case BR_ACQUIRE: {
            struct binder_ptr_cookie pc; in_raw(c, &pc, sizeof(pc));
            if (cmd == BR_INCREFS) INC(g_increfs); else INC(g_acquires);
            out_u32(c, cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE); out_raw(c, &pc, sizeof(pc));
            break;
        }
        case BR_RELEASE: case BR_DECREFS: {
            struct binder_ptr_cookie pc; in_raw(c, &pc, sizeof(pc));
            if (cmd == BR_RELEASE) { INC(g_releases); g_last_release_ptr = pc.ptr; } else { INC(g_decrefs); g_last_decref_ptr = pc.ptr; }
            break;
        }
        case BR_DEAD_BINDER: { binder_uintptr_t cookie; in_raw(c, &cookie, 8); g_dead_cookie = cookie; INC(g_dead); out_u32(c, BC_DEAD_BINDER_DONE); out_u64(c, cookie); break; }
        case BR_CLEAR_DEATH_NOTIFICATION_DONE: { binder_uintptr_t cookie; in_raw(c, &cookie, 8); g_clear_cookie = cookie; INC(g_clear); break; }
        case BR_REPLY: {
            struct binder_transaction_data tr; in_raw(c, &tr, sizeof(tr));
            if (rep && !got) { rep->cmd = cmd; rep->tr = tr; got = 1; }
            else { CHECK(0, "unexpected BR_REPLY"); out_u32(c, BC_FREE_BUFFER); out_u64(c, tr.data.ptr.buffer); }
            break;
        }
        case BR_DEAD_REPLY: case BR_FAILED_REPLY:
            if (rep && !got) { rep->cmd = cmd; got = 1; } else CHECK(0, "unexpected %s", cmd == BR_DEAD_REPLY ? "BR_DEAD_REPLY" : "BR_FAILED_REPLY");
            break;
        case BR_TRANSACTION: case BR_TRANSACTION_SEC_CTX: {
            struct binder_transaction_data_secctx s; memset(&s, 0, sizeof(s));
            in_raw(c, &s, cmd == BR_TRANSACTION ? sizeof(s.transaction_data) : sizeof(s));
            dispatch(c, &s.transaction_data);
            break;
        }
        case BR_ERROR: { int32_t e; in_raw(c, &e, 4); CHECK(0, "BR_ERROR %d", e); break; }
        default: CHECK(0, "unknown return command %#x", cmd); c->in_pos = c->in_n; break;
        }
    }
    return got;
}
static struct reply call(struct tctx* c, uint32_t handle, uint32_t code, const struct parcel* p, uint32_t flags, binder_size_t sg) {
    struct reply rep; memset(&rep, 0, sizeof(rep)); rep.oneway = (flags & TF_ONE_WAY) != 0;
    out_txn(c, sg ? BC_TRANSACTION_SG : BC_TRANSACTION, handle, code, flags | TF_ACCEPT_FDS, p, sg);
    for (;;) {
        int r = talk(c, true);
        if (r < 0) { CHECK(0, "BINDER_WRITE_READ %d", r); rep.cmd = 0; return rep; }
        if (process(c, &rep)) return rep;
    }
}
static void free_reply(struct tctx* c, const struct reply* rep) { if (rep->cmd == BR_REPLY) { out_u32(c, BC_FREE_BUFFER); out_u64(c, rep->tr.data.ptr.buffer); } }
static void p_raw(struct parcel* p, const void* data, size_t n) { memcpy(p->data + p->n, data, n); p->n += (n + 3) & ~(size_t)3; }
static void p_u32(struct parcel* p, uint32_t v) { p_raw(p, &v, 4); }
static void p_name(struct parcel* p, const char* name) { char b[16] = {0}; strncpy(b, name, 15); p_raw(p, b, 16); }
static void p_obj(struct parcel* p, const void* object, size_t size) { p->offs[p->no++] = p->n; p_raw(p, object, size); }
static void p_binder(struct parcel* p, uint64_t ptr, uint64_t cookie, uint32_t flags) {
    struct flat_binder_object o; memset(&o, 0, sizeof(o)); o.hdr.type = BINDER_TYPE_BINDER; o.flags = flags; o.binder = ptr; o.cookie = cookie; p_obj(p, &o, sizeof(o));
}
static void p_handle(struct parcel* p, uint32_t handle) {
    struct flat_binder_object o; memset(&o, 0, sizeof(o)); o.hdr.type = BINDER_TYPE_HANDLE; o.handle = handle; p_obj(p, &o, sizeof(o));
}
static void p_fd(struct parcel* p, int fd) {
    struct binder_fd_object o; memset(&o, 0, sizeof(o)); o.hdr.type = BINDER_TYPE_FD; o.fd = (uint32_t)fd; p_obj(p, &o, sizeof(o));
}
static const uint8_t* tr_data(const struct binder_transaction_data* tr) { return (const uint8_t*)(uintptr_t)tr->data.ptr.buffer; }
static const binder_size_t* tr_offsets(const struct binder_transaction_data* tr) { return (const binder_size_t*)(uintptr_t)tr->data.ptr.offsets; }
static uint32_t tr_u32(const struct binder_transaction_data* tr, size_t at) { uint32_t v = 0; if (at + 4 <= tr->data_size) memcpy(&v, tr_data(tr) + at, 4); return v; }
static bool in_area(uint64_t address, uint64_t n) { return address >= (uintptr_t)proc.map && address + n <= (uintptr_t)proc.map + VM_SIZE; }
static void loop(struct tctx* c, volatile int* quit) { while (!*quit) { if (talk(c, true) < 0) break; process(c, NULL); } }
static int read_all(int fd, char* out, size_t capacity) {
    size_t total = 0; ssize_t n;
    while (total < capacity - 1 && (n = read(fd, out + total, capacity - 1 - total)) > 0) total += (size_t)n;
    out[total] = 0; return (int)total;
}
static int pipe_with(const char* text) {
    int fds[2]; if (pipe(fds)) return -1;
    if (write(fds[1], text, strlen(text)) != (ssize_t)strlen(text)) return -1;
    close(fds[1]); return fds[0];
}
static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

/* ---- the context manager (servicemanager) ---- */
static struct { char name[16]; uint32_t handle; } services[8];
static int service_count;
static volatile int sm_quit;
static int sm_handler(struct tctx* c, const struct binder_transaction_data* tr, struct parcel* reply) {
    CHECK(tr->target.ptr == 0 && tr->cookie == 0, "manager node ptr/cookie %llx/%llx", (unsigned long long)tr->target.ptr, (unsigned long long)tr->cookie);
    CHECK(tr->sender_pid > 0 && tr->sender_euid == getuid(), "sender pid %d euid %u", tr->sender_pid, tr->sender_euid);
    if (tr->code == PING) return 0;
    if (tr->code == SVC_QUIT) { sm_quit = 1; return 0; }
    char name[16] = {0}; if (tr->data_size >= 16) memcpy(name, tr_data(tr), 15);
    int found = -1; for (int i = 0; i < service_count; i++) if (!strcmp(services[i].name, name)) found = i;
    if (tr->code == SVC_ADD) {
        const struct flat_binder_object* o = (const void*)(tr_data(tr) + tr_offsets(tr)[0]);
        CHECK(tr->offsets_size == 8 && o->hdr.type == BINDER_TYPE_HANDLE && o->handle != 0, "added object type %#x handle %u", o->hdr.type, o->handle);
        CHECK(found < 0 && service_count < 8, "duplicate service");
        strcpy(services[service_count].name, name); services[service_count].handle = o->handle; service_count++;
        out_u32(c, BC_ACQUIRE); out_u32(c, o->handle); out_u32(c, BC_INCREFS); out_u32(c, o->handle);   /* keep it past the buffer */
        p_u32(reply, 0); return 0;
    }
    if (tr->code == SVC_GET) { if (found >= 0) p_handle(reply, services[found].handle); else p_u32(reply, 0xFFFFFFFF); return 0; }
    if (tr->code == SVC_INFO && found >= 0) {
        struct binder_node_info_for_ref info; memset(&info, 0, sizeof(info)); info.handle = services[found].handle;
        CHECK(ioctl(proc.fd, BINDER_GET_NODE_INFO_FOR_REF, &info) == 0, "BINDER_GET_NODE_INFO_FOR_REF");
        p_u32(reply, info.strong_count); p_u32(reply, info.weak_count); return 0;
    }
    CHECK(0, "manager code %u", tr->code); return -1;
}
static int run_manager(int ready) {
    role = "sm"; alarm(90);
    bproc_open(&proc, "/dev/binder");
    struct flat_binder_object mgr; memset(&mgr, 0, sizeof(mgr)); mgr.flags = FLAT_BINDER_FLAG_TXN_SECURITY_CTX;
    REQUIRE(ioctl(proc.fd, BINDER_SET_CONTEXT_MGR_EXT, &mgr) == 0, "BINDER_SET_CONTEXT_MGR_EXT");
    CHECK(ioctl(proc.fd, BINDER_SET_CONTEXT_MGR_EXT, &mgr) < 0 && errno == EBUSY, "second context manager not EBUSY");
    struct tctx* c = calloc(1, sizeof(*c)); c->handler = sm_handler;
    out_u32(c, BC_ENTER_LOOPER); REQUIRE(talk(c, false) == 0, "BC_ENTER_LOOPER");
    REQUIRE(write(ready, "s", 1) == 1, "ready pipe"); close(ready);
    while (!sm_quit) {   /* a polled looper, as servicemanager's (Looper + handlePolledCommands) */
        struct pollfd pfd = {proc.fd, POLLIN, 0};
        int n = poll(&pfd, 1, 60000);
        if (n <= 0) { CHECK(0, "manager poll %d", n); break; }
        if (talk(c, true) < 0) break;
        process(c, NULL);
    }
    talk(c, false);
    return failures ? 1 : 0;
}

/* ---- the "echo" service ---- */
static volatile int svc_quit;
static uint32_t seq[8]; static int seq_count; static int32_t oneway_pid = -1;
static pthread_mutex_t svc_lock = PTHREAD_MUTEX_INITIALIZER;
static int svc_handler(struct tctx* c, const struct binder_transaction_data* tr, struct parcel* reply);
static void* svc_thread(void* arg) {
    (void)arg;
    struct tctx* c = calloc(1, sizeof(*c)); c->handler = svc_handler;
    out_u32(c, BC_REGISTER_LOOPER);
    loop(c, &svc_quit);
    ioctl(proc.fd, BINDER_THREAD_EXIT, 0);
    return NULL;
}
static void svc_spawn(void) { pthread_t t; if (!pthread_create(&t, NULL, svc_thread, NULL)) pthread_detach(t); else CHECK(0, "pthread_create"); }
static int svc_handler(struct tctx* c, const struct binder_transaction_data* tr, struct parcel* reply) {
    CHECK(tr->target.ptr == SERVICE_PTR && tr->cookie == SERVICE_COOKIE, "service ptr/cookie %llx/%llx", (unsigned long long)tr->target.ptr, (unsigned long long)tr->cookie);
    CHECK(in_area(tr->data.ptr.buffer, tr->data_size) && tr->sender_euid == getuid(), "buffer in the receive area, euid");
    switch (tr->code) {
    case ECHO: {   /* data: pid (u32), text -> reply: reversed text, the sender pid seen */
        int32_t claimed = (int32_t)tr_u32(tr, 0);
        const char* text = (const char*)tr_data(tr) + 4; size_t n = strnlen(text, tr->data_size - 4);
        char out[64] = {0}; for (size_t i = 0; i < n && i < 63; i++) out[i] = text[n - 1 - i];
        p_u32(reply, (uint32_t)tr->sender_pid); p_u32(reply, claimed == tr->sender_pid); p_raw(reply, out, n + 1);
        return 0;
    }
    case GETFD: {
        int fd = pipe_with("fd-from-service\n"); CHECK(fd >= 0, "pipe"); p_fd(reply, fd);
        /* the kernel takes its own reference at BC_REPLY: close ours right after the reply is written */
        out_u32(c, BC_FREE_BUFFER); out_u64(c, tr->data.ptr.buffer);
        out_txn(c, BC_REPLY, 0, 0, 0, reply, 0); CHECK(talk(c, false) == 0, "reply with fd");
        close(fd); reply->n = 0; reply->no = 0;
        return 1;
    }
    case PUTFD: {
        const struct binder_fd_object* o = (const void*)(tr_data(tr) + tr_offsets(tr)[0]);
        int fd = (int)o->fd; char text[64] = {0};
        CHECK(tr->offsets_size == 8 && o->hdr.type == BINDER_TYPE_FD && fd >= 0, "fd object");
        CHECK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0, "received fd is close-on-exec");
        int n = read_all(fd, text, sizeof(text)); close(fd);
        p_u32(reply, (uint32_t)n); p_raw(reply, text, (size_t)n + 1); return 0;
    }
    case SG: {
        CHECK(tr->offsets_size == 24, "three sg objects");
        const struct binder_buffer_object* parent = (const void*)(tr_data(tr) + tr_offsets(tr)[0]);
        const struct binder_buffer_object* child = (const void*)(tr_data(tr) + tr_offsets(tr)[1]);
        const struct binder_fd_array_object* fda = (const void*)(tr_data(tr) + tr_offsets(tr)[2]);
        bool ok = parent->hdr.type == BINDER_TYPE_PTR && child->hdr.type == BINDER_TYPE_PTR && fda->hdr.type == BINDER_TYPE_FDA;
        ok = ok && in_area(parent->buffer, parent->length) && in_area(child->buffer, child->length);
        struct { uint64_t child; uint32_t fds[2]; uint32_t magic; } copy = {0};
        if (ok) memcpy(&copy, (const void*)(uintptr_t)parent->buffer, sizeof(copy));
        ok = ok && copy.child == child->buffer && copy.magic == 0x5047 && !strcmp((const char*)(uintptr_t)child->buffer, "scatter-gather child");
        char a[8] = {0}, b[8] = {0};
        if (ok) { read_all((int)copy.fds[0], a, sizeof(a)); read_all((int)copy.fds[1], b, sizeof(b)); close((int)copy.fds[0]); close((int)copy.fds[1]); }
        ok = ok && !strcmp(a, "A") && !strcmp(b, "B");
        CHECK(ok, "scatter-gather parent fixup and fd array");
        p_u32(reply, ok); return 0;
    }
    case CALLBACK: {   /* calls the caller's object back while the caller waits */
        const struct flat_binder_object* o = (const void*)(tr_data(tr) + tr_offsets(tr)[0]);
        CHECK(tr->offsets_size == 8 && o->hdr.type == BINDER_TYPE_HANDLE, "callback object type %#x", o->hdr.type);
        struct parcel p; memset(&p, 0, sizeof(p)); p_u32(&p, 77);
        struct reply r = call(c, o->handle, PING_BACK, &p, 0, 0);
        uint32_t value = r.cmd == BR_REPLY ? tr_u32(&r.tr, 0) : 0;
        CHECK(r.cmd == BR_REPLY && value == 77 + 1000, "nested call back: cmd %#x value %u", r.cmd, value);
        free_reply(c, &r);
        p_u32(reply, value); return 0;
    }
    case ONEWAY:
        pthread_mutex_lock(&svc_lock);
        if (seq_count < 8) seq[seq_count++] = tr_u32(tr, 0);
        oneway_pid = tr->sender_pid;
        pthread_mutex_unlock(&svc_lock);
        CHECK(tr->flags & TF_ONE_WAY, "one-way flag");
        return 0;
    case GETSEQ:
        pthread_mutex_lock(&svc_lock);
        p_u32(reply, (uint32_t)seq_count); for (int i = 0; i < seq_count; i++) p_u32(reply, seq[i]); p_u32(reply, (uint32_t)oneway_pid);
        pthread_mutex_unlock(&svc_lock);
        return 0;
    case SLOW: usleep(400000); p_u32(reply, 1); return 0;
    case STATS: p_u32(reply, (uint32_t)g_spawn); p_u32(reply, (uint32_t)g_increfs); p_u32(reply, (uint32_t)g_acquires); return 0;
    case DEBUGINFO: {
        struct binder_node_debug_info info; memset(&info, 0, sizeof(info));
        CHECK(ioctl(proc.fd, BINDER_GET_NODE_DEBUG_INFO, &info) == 0, "BINDER_GET_NODE_DEBUG_INFO");
        p_u32(reply, info.ptr == SERVICE_PTR && info.cookie == SERVICE_COOKIE && info.has_strong_ref && info.has_weak_ref);
        info.ptr = SERVICE_PTR; CHECK(ioctl(proc.fd, BINDER_GET_NODE_DEBUG_INFO, &info) == 0 && info.ptr == 0, "no node after the last");
        return 0;
    }
    case QUIT: _exit(failures ? 1 : 0);
    default: CHECK(0, "service code %u", tr->code); return -1;
    }
}
static int run_service(int ready) {
    role = "echo"; alarm(90);
    bproc_open(&proc, "/dev/binder");
    uint32_t max = 2; REQUIRE(ioctl(proc.fd, BINDER_SET_MAX_THREADS, &max) == 0, "BINDER_SET_MAX_THREADS");
    struct tctx* c = calloc(1, sizeof(*c)); c->handler = svc_handler;
    struct parcel p; memset(&p, 0, sizeof(p)); p_name(&p, "echo");
    p_binder(&p, SERVICE_PTR, SERVICE_COOKIE, 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS);
    struct reply r = call(c, 0, SVC_ADD, &p, 0, 0);   /* no reference to handle 0 needed for a call */
    REQUIRE(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == 0, "addService: cmd %#x", r.cmd);
    free_reply(c, &r);
    CHECK(g_increfs == 1 && g_acquires == 1, "BR_INCREFS/BR_ACQUIRE for the new node: %d/%d", g_increfs, g_acquires);
    g_spawn_hook = svc_spawn;
    out_u32(c, BC_ENTER_LOOPER);
    REQUIRE(write(ready, "s", 1) == 1, "ready pipe"); close(ready);
    loop(c, &svc_quit);
    return failures ? 1 : 0;
}

/* ---- the client ---- */
static volatile int slow_done;
static int client_handler(struct tctx* c, const struct binder_transaction_data* tr, struct parcel* reply) {
    (void)c;
    CHECK(tr->code == PING_BACK && tr->target.ptr == CALLBACK_PTR && tr->cookie == CALLBACK_COOKIE, "callback code %u ptr %llx", tr->code, (unsigned long long)tr->target.ptr);
    p_u32(reply, tr_u32(tr, 0) + 1000); return 0;
}
static void* slow_thread(void* arg) {
    uint32_t handle = (uint32_t)(uintptr_t)arg;
    struct tctx* c = calloc(1, sizeof(*c));
    struct reply r = call(c, handle, SLOW, NULL, 0, 0);
    CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == 1, "slow call");
    free_reply(c, &r); talk(c, false);
    slow_done = 1;
    CHECK(ioctl(proc.fd, BINDER_THREAD_EXIT, 0) == 0, "BINDER_THREAD_EXIT");
    free(c); return NULL;
}
/* Reads until `cond` holds (proc work: needs a looper thread), up to `ms`. */
static bool wait_for(struct tctx* c, volatile int* counter, int target, int ms) {
    uint64_t until = now_ms() + (uint64_t)ms;
    while (*counter < target && now_ms() < until) {
        struct pollfd pfd = {proc.fd, POLLIN, 0};
        if (c->out_n) talk(c, false);
        if (poll(&pfd, 1, 50) > 0) { talk(c, true); process(c, NULL); }
    }
    return *counter >= target;
}
static uint32_t get_service(struct tctx* c, const char* name) {
    struct parcel p; memset(&p, 0, sizeof(p)); p_name(&p, name);
    struct reply r = call(c, 0, SVC_GET, &p, 0, 0);
    uint32_t handle = 0;
    if (r.cmd == BR_REPLY && r.tr.offsets_size == 8) {
        const struct flat_binder_object* o = (const void*)(tr_data(&r.tr) + tr_offsets(&r.tr)[0]);
        if (o->hdr.type == BINDER_TYPE_HANDLE) handle = o->handle;
    }
    if (handle) { out_u32(c, BC_INCREFS); out_u32(c, handle); out_u32(c, BC_ACQUIRE); out_u32(c, handle); }   /* BpBinder: weak + strong */
    free_reply(c, &r);
    return handle;
}
static void info(struct tctx* c, uint32_t* strong, uint32_t* weak) {
    struct parcel p; memset(&p, 0, sizeof(p)); p_name(&p, "echo");
    struct reply r = call(c, 0, SVC_INFO, &p, 0, 0);
    *strong = r.cmd == BR_REPLY ? tr_u32(&r.tr, 0) : 0; *weak = r.cmd == BR_REPLY ? tr_u32(&r.tr, 4) : 0;
    free_reply(c, &r);
}
static void time_up(int number) {   /* the test may be init, which no signal ends that it does not handle */
    (void)number; static const char text[] = "[64] BINDER FAIL: the time limit ended the test\n";
    if (write(1, text, sizeof(text) - 1) < 0) {}
    _exit(142);
}
int main(int argc, char** argv) {
    signal(SIGALRM, time_up); alarm(100);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && argv[1][0] == 'u') {   /* the desktop user, outside of Android's container: never everybody's service manager */
        int fd = open("/dev/binder", O_RDWR | O_CLOEXEC); struct flat_binder_object mgr; memset(&mgr, 0, sizeof(mgr)); role = "user";
        CHECK(fd >= 0 && ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &mgr) < 0 && errno == EPERM, "the desktop user became the context manager");
        CHECK(fd >= 0 && ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) < 0 && errno == EPERM, "the desktop user became the context manager (old call)");
        return failures ? 1 : 0;
    }
    int ready[2]; REQUIRE(pipe(ready) == 0, "pipe");
    pid_t manager = fork(); REQUIRE(manager >= 0, "fork");
    if (!manager) { close(ready[0]); _exit(run_manager(ready[1])); }
    char token; REQUIRE(read(ready[0], &token, 1) == 1, "manager ready");
    pid_t service = fork(); REQUIRE(service >= 0, "fork");
    if (!service) { close(ready[0]); _exit(run_service(ready[1])); }
    REQUIRE(read(ready[0], &token, 1) == 1, "service ready");
    close(ready[0]); close(ready[1]);

    /* rules of the descriptor */
    bproc_open(&proc, "/dev/binder");
    struct stat st; CHECK(stat("/dev/binder", &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 10, "stat /dev/binder");
    CHECK(mmap(NULL, VM_SIZE, PROT_READ, MAP_PRIVATE, proc.fd, 0) == MAP_FAILED && errno == EBUSY, "second mmap not EBUSY");
    int other = open("/dev/binder", O_RDWR | O_CLOEXEC);
    CHECK(other >= 0 && mmap(NULL, VM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, other, 0) == MAP_FAILED && errno == EPERM, "writable mapping not EPERM");
    /* a receive area can never become writable for its owner: private (libbinder's way) or shared, also when it moved */
    CHECK(mprotect(proc.map, VM_SIZE, PROT_READ | PROT_WRITE) < 0 && errno == EACCES, "private receive area made writable");
    CHECK(mprotect(proc.map + 4096, 4096, PROT_WRITE) < 0 && errno == EACCES, "a page of the receive area made writable");
    uint8_t* area = mmap(NULL, 65536, PROT_READ, MAP_SHARED, other, 0); CHECK(area != MAP_FAILED, "shared receive area");
    CHECK(mprotect(area, 65536, PROT_READ | PROT_WRITE) < 0 && errno == EACCES, "shared receive area made writable");
    area = mremap(area, 65536, 131072, MREMAP_MAYMOVE); CHECK(area != MAP_FAILED, "mremap of a receive area");
    CHECK(mprotect(area, 65536, PROT_READ | PROT_WRITE) < 0 && errno == EACCES, "moved receive area made writable");
    CHECK(mprotect(area, 65536, PROT_READ) == 0, "mprotect to read-only"); munmap(area, 131072);
    CHECK(ioctl(other, _IOW('b', 99, int), 0) < 0 && errno == EINVAL, "unknown ioctl not EINVAL");
    struct flat_binder_object mgr; memset(&mgr, 0, sizeof(mgr));
    CHECK(ioctl(other, BINDER_SET_CONTEXT_MGR_EXT, &mgr) < 0 && errno == EBUSY, "second context manager not EBUSY");
    close(other);
    uint32_t zero = 0; CHECK(ioctl(proc.fd, BINDER_SET_MAX_THREADS, &zero) == 0, "BINDER_SET_MAX_THREADS");
    struct pollfd pfd = {proc.fd, POLLIN, 0}; CHECK(poll(&pfd, 1, 0) == 0, "idle descriptor polls readable");
    struct tctx* c = calloc(1, sizeof(*c)); c->handler = client_handler;
    out_u32(c, BC_ENTER_LOOPER);   /* proc work (reference news, death notices) comes to loopers */

    /* handle 0 */
    struct reply r = call(c, 0, PING, NULL, 0, 0);
    CHECK(r.cmd == BR_REPLY && r.tr.data_size == 0, "ping the manager: %#x", r.cmd); free_reply(c, &r);
    out_u32(c, BC_INCREFS); out_u32(c, 0); out_u32(c, BC_ACQUIRE); out_u32(c, 0);
    r = call(c, 77, PING, NULL, 0, 0); CHECK(r.cmd == BR_FAILED_REPLY, "call on an unknown handle: %#x", r.cmd);
    struct binder_extended_error ee; memset(&ee, 0, sizeof(ee));
    CHECK(ioctl(proc.fd, BINDER_GET_EXTENDED_ERROR, &ee) == 0 && ee.command == BR_FAILED_REPLY && ee.id != 0, "extended error %#x", ee.command);
    int fd = pipe_with("x"); struct parcel p; memset(&p, 0, sizeof(p)); p_fd(&p, fd);
    r = call(c, 0, PING, &p, 0, 0); CHECK(r.cmd == BR_FAILED_REPLY, "fd to a node without ACCEPTS_FDS: %#x", r.cmd); close(fd);

    /* services */
    uint32_t echo = get_service(c, "echo"); CHECK(echo > 0, "getService echo");
    memset(&p, 0, sizeof(p)); p_u32(&p, (uint32_t)getpid()); p_raw(&p, "hello binder", 13);
    r = call(c, echo, ECHO, &p, 0, 0);
    CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == (uint32_t)getpid() && tr_u32(&r.tr, 4) == 1 && !strcmp((const char*)tr_data(&r.tr) + 8, "rednib olleh"),
          "echo: cmd %#x pid %u", r.cmd, tr_u32(&r.tr, 0));
    CHECK(in_area(r.tr.data.ptr.buffer, r.tr.data_size) && r.tr.sender_pid == 0, "reply in the receive area, no sender pid");
    free_reply(c, &r);

    r = call(c, echo, GETFD, NULL, 0, 0);
    if (r.cmd == BR_REPLY && r.tr.offsets_size == 8) {
        const struct binder_fd_object* o = (const void*)(tr_data(&r.tr) + tr_offsets(&r.tr)[0]);
        int got = (int)o->fd; char text[64];
        CHECK(o->hdr.type == BINDER_TYPE_FD && (fcntl(got, F_GETFD) & FD_CLOEXEC) && fstat(got, &st) == 0 && S_ISFIFO(st.st_mode), "fd from the service");
        read_all(got, text, sizeof(text)); close(got);
        CHECK(!strcmp(text, "fd-from-service\n"), "fd content '%s'", text);
    } else CHECK(0, "GETFD reply %#x", r.cmd);
    free_reply(c, &r);

    fd = pipe_with("client-data-123"); memset(&p, 0, sizeof(p)); p_fd(&p, fd);
    r = call(c, echo, PUTFD, &p, 0, 0); close(fd);
    CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == 15 && !strcmp((const char*)tr_data(&r.tr) + 4, "client-data-123"), "fd to the service");
    free_reply(c, &r);

    /* scatter-gather: a parent buffer pointing at a child buffer, and an fd array inside the parent */
    static char child[32] = "scatter-gather child";
    static struct { uint64_t child; uint32_t fds[2]; uint32_t magic; } parent;
    parent.child = (uintptr_t)child; parent.fds[0] = (uint32_t)pipe_with("A"); parent.fds[1] = (uint32_t)pipe_with("B"); parent.magic = 0x5047;
    memset(&p, 0, sizeof(p));
    struct binder_buffer_object bp; memset(&bp, 0, sizeof(bp));
    bp.hdr.type = BINDER_TYPE_PTR; bp.buffer = (uintptr_t)&parent; bp.length = sizeof(parent); p_obj(&p, &bp, sizeof(bp));
    bp.flags = BINDER_BUFFER_FLAG_HAS_PARENT; bp.buffer = (uintptr_t)child; bp.length = strlen(child) + 1; bp.parent = 0; bp.parent_offset = offsetof(__typeof__(parent), child);
    p_obj(&p, &bp, sizeof(bp));
    struct binder_fd_array_object fda; memset(&fda, 0, sizeof(fda));
    fda.hdr.type = BINDER_TYPE_FDA; fda.num_fds = 2; fda.parent = 0; fda.parent_offset = offsetof(__typeof__(parent), fds); p_obj(&p, &fda, sizeof(fda));
    r = call(c, echo, SG, &p, 0, ((sizeof(parent) + 7) & ~7UL) + ((strlen(child) + 1 + 7) & ~7UL));
    CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == 1, "scatter-gather call %#x", r.cmd);
    free_reply(c, &r); close((int)parent.fds[0]); close((int)parent.fds[1]);
    CHECK(parent.child == (uintptr_t)child, "the sender's buffer is untouched");

    /* a call back into this thread while it waits; the service drops the object afterwards */
    int increfs = g_increfs, acquires = g_acquires;
    memset(&p, 0, sizeof(p)); p_binder(&p, CALLBACK_PTR, CALLBACK_COOKIE, 0x7f);
    r = call(c, echo, CALLBACK, &p, 0, 0);
    CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == 1077, "nested call: %#x %u", r.cmd, tr_u32(&r.tr, 0));
    free_reply(c, &r);
    CHECK(g_increfs == increfs + 1 && g_acquires == acquires + 1, "BR_INCREFS/BR_ACQUIRE for the callback object");
    CHECK(wait_for(c, &g_decrefs, 1, 3000) && g_last_decref_ptr == CALLBACK_PTR && g_releases >= 1 && g_last_release_ptr == CALLBACK_PTR,
          "BR_RELEASE/BR_DECREFS when the service let go: %d/%d", g_releases, g_decrefs);

    /* one-way calls keep their order and carry no sender pid */
    for (uint32_t i = 1; i <= 5; i++) {
        memset(&p, 0, sizeof(p)); p_u32(&p, i);
        r = call(c, echo, ONEWAY, &p, TF_ONE_WAY, 0); CHECK(r.cmd == BR_TRANSACTION_COMPLETE, "one-way %u: %#x", i, r.cmd);
    }
    /* a synchronous call is not ordered after pending one-way calls (Linux neither): ask until all five ran */
    for (uint64_t until = now_ms() + 60000;; usleep(20000)) {
        r = call(c, echo, GETSEQ, NULL, 0, 0);
        if (r.cmd != BR_REPLY || tr_u32(&r.tr, 0) == 5 || now_ms() > until) break;
        free_reply(c, &r);
    }
    CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == 5 && tr_u32(&r.tr, 4) == 1 && tr_u32(&r.tr, 8) == 2 && tr_u32(&r.tr, 12) == 3 &&
          tr_u32(&r.tr, 16) == 4 && tr_u32(&r.tr, 20) == 5 && tr_u32(&r.tr, 24) == 0, "one-way order / pid: count %u [%u %u %u %u %u] pid %u",
          tr_u32(&r.tr, 0), tr_u32(&r.tr, 4), tr_u32(&r.tr, 8), tr_u32(&r.tr, 12), tr_u32(&r.tr, 16), tr_u32(&r.tr, 20), tr_u32(&r.tr, 24));
    free_reply(c, &r);

    /* two calls at once: a slow one on another thread, a quick one here, served by two looper threads */
    pthread_t slow; CHECK(pthread_create(&slow, NULL, slow_thread, (void*)(uintptr_t)echo) == 0, "thread");
    usleep(100000);
    memset(&p, 0, sizeof(p)); p_u32(&p, (uint32_t)getpid()); p_raw(&p, "ab", 3);
    uint64_t started = now_ms();
    r = call(c, echo, ECHO, &p, 0, 0);
    CHECK(r.cmd == BR_REPLY && !slow_done, "quick call finished during the slow one (%llu ms)", (unsigned long long)(now_ms() - started));
    free_reply(c, &r);
    pthread_join(slow, NULL);
    r = call(c, echo, STATS, NULL, 0, 0);
    CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) >= 1, "BR_SPAWN_LOOPER reached the service: %u", tr_u32(&r.tr, 0));
    free_reply(c, &r);
    r = call(c, echo, DEBUGINFO, NULL, 0, 0); CHECK(r.cmd == BR_REPLY && tr_u32(&r.tr, 0) == 1, "node debug info"); free_reply(c, &r);

    /* reference counts as the manager sees them */
    uint32_t strong, weak; info(c, &strong, &weak);
    CHECK(strong == 2 && weak == 0, "node info with two holders: strong %u weak %u", strong, weak);
    out_u32(c, BC_RELEASE); out_u32(c, echo); out_u32(c, BC_DECREFS); out_u32(c, echo);
    info(c, &strong, &weak);
    CHECK(strong == 1, "node info after the client let go: strong %u", strong);
    echo = get_service(c, "echo"); CHECK(echo > 0, "getService again");

    /* death */
    out_u32(c, BC_REQUEST_DEATH_NOTIFICATION); out_u32(c, echo); out_u64(c, DEATH_COOKIE);
    r = call(c, echo, QUIT, NULL, TF_ONE_WAY, 0); CHECK(r.cmd == BR_TRANSACTION_COMPLETE, "quit");
    int status = 0; CHECK(waitpid(service, &status, 0) == service && WIFEXITED(status) && WEXITSTATUS(status) == 0, "service exit status %#x", status);
    CHECK(wait_for(c, &g_dead, 1, 3000) && g_dead_cookie == DEATH_COOKIE, "BR_DEAD_BINDER");
    out_u32(c, BC_CLEAR_DEATH_NOTIFICATION); out_u32(c, echo); out_u64(c, DEATH_COOKIE);
    CHECK(wait_for(c, &g_clear, 1, 3000) && g_clear_cookie == DEATH_COOKIE, "BR_CLEAR_DEATH_NOTIFICATION_DONE");
    memset(&p, 0, sizeof(p)); p_u32(&p, 1); r = call(c, echo, ECHO, &p, 0, 0); CHECK(r.cmd == BR_DEAD_REPLY, "call to a dead object: %#x", r.cmd);
    out_u32(c, BC_RELEASE); out_u32(c, echo); out_u32(c, BC_DECREFS); out_u32(c, echo);
    memset(&p, 0, sizeof(p)); p_name(&p, "echo"); p_u32(&p, 0);
    r = call(c, 0, SVC_INFO, &p, 0, 0); CHECK(r.cmd == BR_REPLY, "manager still answers"); free_reply(c, &r);

    /* another context: /dev/hwbinder has no manager */
    struct bproc saved = proc; bproc_open(&proc, "/dev/hwbinder");
    struct tctx* h = calloc(1, sizeof(*h));
    r = call(h, 0, PING, NULL, 0, 0); CHECK(r.cmd == BR_DEAD_REPLY, "hwbinder without a manager: %#x", r.cmd);
    talk(h, false); close(proc.fd); munmap(proc.map, VM_SIZE); proc = saved; free(h);

    r = call(c, 0, SVC_QUIT, NULL, 0, 0); CHECK(r.cmd == BR_REPLY, "manager quit"); free_reply(c, &r);
    talk(c, false);
    CHECK(waitpid(manager, &status, 0) == manager && WIFEXITED(status) && WEXITSTATUS(status) == 0, "manager exit status %#x", status);
    close(proc.fd); munmap(proc.map, VM_SIZE);
    if (failures) { dprintf(1, "[64] BINDER FAILED: %d checks\n", failures); return 1; }
    dprintf(1, "[64] BINDER ALL PASSED: contexts, handle 0, translation, fds, scatter-gather, nested, one-way, threads, refcounts, death\n");
    return 0;
}
