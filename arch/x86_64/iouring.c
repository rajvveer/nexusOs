/* io_uring (kabi3, wave 3): io_uring_setup (425), io_uring_enter (426), io_uring_register (427), Linux 6.12 ABI.
 *
 * Rings: the SQ and CQ rings share one region (IORING_FEAT_SINGLE_MMAP) and the SQE array is a second one; both are
 * pinned pages of shared-memory files that mmap(2) of the ring fd maps at IORING_OFF_SQ_RING / CQ_RING / SQES
 * (kernel.c memory_map -> iouring_mapping; ring-mapped provided buffers at IORING_OFF_PBUF_RING | bgid << 16 when
 * IOU_PBUF_RING_MMAP). The kernel reads SQEs and writes CQEs through its direct map; head/tail are acquire/release.
 *
 * Execution: an SQE is turned into the system call that does the same work and issued through native_dispatch
 * (vector IOURING_SYSCALL_VECTOR: no seccomp - Linux's io_uring bypasses seccomp too - and no signal delivery), so
 * every opcode has its system call's semantics, permission checks (Landlock included), errors and EINTR handling.
 * A request's file (a registered one with IOSQE_FIXED_FILE, else the descriptor) is resolved and pinned when the
 * request is issued (IORING_FEAT_LINKED_FILE) and reaches the call as descriptor IOURING_FIXED_FD (file_get asks
 * iouring_fixed_file, per thread), so closing or reusing the number afterwards does not change the request's file.
 * - pollable files (sockets, pipes, eventfd, ttys, other rings...): issued with O_NONBLOCK; -EAGAIN arms a poll hook
 *   (event.c) on the description and the request is retried when the description changes (IORING_FEAT_FAST_POLL);
 *   READ/WRITE on an O_NONBLOCK description or with RWF_NOWAIT complete with -EAGAIN instead (as Linux);
 * - calls that may sleep (fsync, fallocate, open, statx, path operations, xattrs, splice, tee, waitid, futex wait...)
 *   and IOSQE_ASYNC requests run on io-wq workers: kernel-only threads of the submitting process (process.c
 *   task_io_worker, comm "iou-wrk-PID", all signals blocked, ignored by exec's/unshare's single-thread rules as
 *   Linux PF_IO_WORKER), at most IORING_REGISTER_IOWQ_MAX_WORKERS (bounded + unbounded) per ring and process;
 * - regular-file reads and writes run inline at submission (a cached Linux read does too);
 * - a per-process poller worker retries armed polls and expires timeouts; a thread waiting in io_uring_enter does it
 *   as well (no context switch when the application waits for its completions);
 * - SQPOLL: a thread of the creating process polls the SQ every millisecond, sleeps after sq_thread_idle with
 *   IORING_SQ_NEED_WAKEUP set until IORING_ENTER_SQ_WAKEUP.
 * Requests belong to the submitting process: its exit or exec cancels them (-ECANCELED CQEs), closing the ring
 * cancels all. Running requests are cancelled by interrupting their worker (-EALREADY to the canceller).
 * CQ overflow (IORING_FEAT_NODROP): CQEs that do not fit are kept in order in a kernel list (IORING_SQ_CQ_OVERFLOW
 * set), flushed as the application consumes; beyond max(4096, 4 x CQ entries) kept entries cq.overflow counts the
 * dropped ones (bounded kernel memory per ring).
 * Kernel memory (rings, requests, tables, buffer groups, kept CQEs, credentials) counts for the user who made the ring, at
 * most an eighth of the memory (ENOMEM; EAGAIN for submissions).
 * Locking: the big kernel lock (submitters, workers and the SQPOLL thread all hold it while touching ring state). It is let
 * go inside a request's call and when the last reference of a file goes (fd_unpin): whatever is given up leaves its table
 * first, a request that a thread is at has a state that no walk touches, and rings and buffer groups are counted. */
#include "native.h"
#include "uaccess.h"
#include "../../kernel/string.h"

struct sqe {
    uint8_t opcode, flags; uint16_t ioprio; int32_t fd;
    uint64_t off;              /* off, addr2, cmd_op */
    uint64_t addr;             /* addr, splice_off_in, level|optname */
    uint32_t len, op_flags;    /* rw_flags, poll32_events, msg_flags, timeout_flags, open_flags, ... */
    uint64_t user_data;
    uint16_t buf_index, personality; uint32_t file_index;   /* buf_group; splice_fd_in, optlen, addr_len (low 16) */
    uint64_t addr3, pad;
};
_Static_assert(sizeof(struct sqe) == 64, "io_uring_sqe ABI");
enum { OP_NOP, OP_READV, OP_WRITEV, OP_FSYNC, OP_READ_FIXED, OP_WRITE_FIXED, OP_POLL_ADD, OP_POLL_REMOVE,
       OP_SYNC_FILE_RANGE, OP_SENDMSG, OP_RECVMSG, OP_TIMEOUT, OP_TIMEOUT_REMOVE, OP_ACCEPT, OP_ASYNC_CANCEL,
       OP_LINK_TIMEOUT, OP_CONNECT, OP_FALLOCATE, OP_OPENAT, OP_CLOSE, OP_FILES_UPDATE, OP_STATX, OP_READ, OP_WRITE,
       OP_FADVISE, OP_MADVISE, OP_SEND, OP_RECV, OP_OPENAT2, OP_EPOLL_CTL, OP_SPLICE, OP_PROVIDE_BUFFERS,
       OP_REMOVE_BUFFERS, OP_TEE, OP_SHUTDOWN, OP_RENAMEAT, OP_UNLINKAT, OP_MKDIRAT, OP_SYMLINKAT, OP_LINKAT,
       OP_MSG_RING, OP_FSETXATTR, OP_SETXATTR, OP_FGETXATTR, OP_GETXATTR, OP_SOCKET, OP_URING_CMD, OP_SEND_ZC,
       OP_SENDMSG_ZC, OP_READ_MULTISHOT, OP_WAITID, OP_FUTEX_WAIT, OP_FUTEX_WAKE, OP_FUTEX_WAITV,
       OP_FIXED_FD_INSTALL, OP_FTRUNCATE, OP_BIND, OP_LISTEN, OP_LAST };
#define F_OK 1u      /* implemented (IORING_REGISTER_PROBE) */
#define F_FILE 2u    /* sqe->fd (or a registered file) is the request's file */
#define F_IN 4u      /* pollable file: waits for POLLIN */
#define F_OUT 8u     /* pollable file: waits for POLLOUT */
#define F_BLOCK 16u  /* may sleep: an io-wq worker runs it */
#define F_RW 32u     /* read/write family: a short transfer fails a link, IOPOLL rings allow it */
#define F_BUFSEL 64u /* IOSQE_BUFFER_SELECT allowed */
static const uint8_t op_info[OP_LAST] = {
    [OP_NOP] = F_OK, [OP_READV] = F_OK | F_FILE | F_IN | F_RW | F_BUFSEL, [OP_WRITEV] = F_OK | F_FILE | F_OUT | F_RW,
    [OP_FSYNC] = F_OK | F_FILE | F_BLOCK, [OP_READ_FIXED] = F_OK | F_FILE | F_IN | F_RW,
    [OP_WRITE_FIXED] = F_OK | F_FILE | F_OUT | F_RW, [OP_POLL_ADD] = F_OK | F_FILE, [OP_POLL_REMOVE] = F_OK,
    [OP_SYNC_FILE_RANGE] = F_OK | F_FILE | F_BLOCK, [OP_SENDMSG] = F_OK | F_FILE | F_OUT, [OP_RECVMSG] = F_OK | F_FILE | F_IN | F_BUFSEL,
    [OP_TIMEOUT] = F_OK, [OP_TIMEOUT_REMOVE] = F_OK, [OP_ACCEPT] = F_OK | F_FILE | F_IN, [OP_ASYNC_CANCEL] = F_OK,
    [OP_LINK_TIMEOUT] = F_OK, [OP_CONNECT] = F_OK | F_FILE | F_OUT, [OP_FALLOCATE] = F_OK | F_FILE | F_BLOCK,
    [OP_OPENAT] = F_OK | F_BLOCK, [OP_CLOSE] = F_OK, [OP_FILES_UPDATE] = F_OK, [OP_STATX] = F_OK | F_BLOCK,
    [OP_READ] = F_OK | F_FILE | F_IN | F_RW | F_BUFSEL, [OP_WRITE] = F_OK | F_FILE | F_OUT | F_RW,
    [OP_FADVISE] = F_OK | F_FILE | F_BLOCK, [OP_MADVISE] = F_OK | F_BLOCK, [OP_SEND] = F_OK | F_FILE | F_OUT,
    [OP_RECV] = F_OK | F_FILE | F_IN | F_BUFSEL, [OP_OPENAT2] = F_OK | F_BLOCK, [OP_EPOLL_CTL] = F_OK,
    [OP_SPLICE] = F_OK | F_FILE | F_BLOCK, [OP_PROVIDE_BUFFERS] = F_OK, [OP_REMOVE_BUFFERS] = F_OK,
    [OP_TEE] = F_OK | F_FILE | F_BLOCK, [OP_SHUTDOWN] = F_OK | F_FILE, [OP_RENAMEAT] = F_OK | F_BLOCK,
    [OP_UNLINKAT] = F_OK | F_BLOCK, [OP_MKDIRAT] = F_OK | F_BLOCK, [OP_SYMLINKAT] = F_OK | F_BLOCK,
    [OP_LINKAT] = F_OK | F_BLOCK, [OP_MSG_RING] = F_OK | F_FILE, [OP_FSETXATTR] = F_OK | F_FILE | F_BLOCK,
    [OP_SETXATTR] = F_OK | F_BLOCK, [OP_FGETXATTR] = F_OK | F_FILE | F_BLOCK, [OP_GETXATTR] = F_OK | F_BLOCK,
    [OP_SOCKET] = F_OK, [OP_URING_CMD] = F_OK | F_FILE, [OP_SEND_ZC] = F_OK | F_FILE | F_OUT,
    [OP_SENDMSG_ZC] = F_OK | F_FILE | F_OUT, [OP_READ_MULTISHOT] = F_OK | F_FILE | F_IN | F_BUFSEL,
    [OP_WAITID] = F_OK | F_BLOCK, [OP_FUTEX_WAIT] = F_OK | F_BLOCK, [OP_FUTEX_WAKE] = F_OK, [OP_FUTEX_WAITV] = F_OK | F_BLOCK,
    [OP_FIXED_FD_INSTALL] = F_OK | F_FILE, [OP_FTRUNCATE] = F_OK | F_FILE | F_BLOCK, [OP_BIND] = F_OK | F_FILE,
    [OP_LISTEN] = F_OK | F_FILE,
};
#define SQE_FIXED_FILE 1u
#define SQE_IO_DRAIN 2u
#define SQE_IO_LINK 4u
#define SQE_IO_HARDLINK 8u
#define SQE_ASYNC 16u
#define SQE_BUFFER_SELECT 32u
#define SQE_CQE_SKIP_SUCCESS 64u
#define SETUP_IOPOLL 1u
#define SETUP_SQPOLL 2u
#define SETUP_SQ_AFF 4u
#define SETUP_CQSIZE 8u
#define SETUP_CLAMP 16u
#define SETUP_ATTACH_WQ 32u
#define SETUP_R_DISABLED 64u
#define SETUP_SUBMIT_ALL 128u
#define SETUP_COOP_TASKRUN 256u
#define SETUP_TASKRUN_FLAG 512u
#define SETUP_SQE128 1024u
#define SETUP_CQE32 2048u
#define SETUP_SINGLE_ISSUER 4096u
#define SETUP_DEFER_TASKRUN 8192u
#define SETUP_NO_SQARRAY 65536u
#define FEATURES 0x3FFFu   /* SINGLE_MMAP .. REG_REG_RING */
#define CQE_F_BUFFER 1u
#define CQE_F_MORE 2u
#define CQE_F_NOTIF 8u
#define SQ_NEED_WAKEUP 1u
#define SQ_CQ_OVERFLOW 2u
#define SQ_TASKRUN 4u   /* abi3b: IORING_SQ_TASKRUN - deferred completions wait for io_uring_enter(GETEVENTS) */
#define FILE_INDEX_ALLOC 0xFFFFFFFFu
/* ring region layout (reported through io_uring_params) */
#define R_SQ_HEAD 0
#define R_SQ_TAIL 64
#define R_CQ_HEAD 128
#define R_CQ_TAIL 192
#define R_SQ_MASK 256
#define R_CQ_MASK 260
#define R_SQ_ENTRIES 264
#define R_CQ_ENTRIES 268
#define R_SQ_DROPPED 272
#define R_SQ_FLAGS 276
#define R_CQ_FLAGS 280
#define R_CQ_OVERFLOW 284
#define R_CQES 320
#define OVERFLOW_MAX 4096u
#define MAX_RING_FDS 16
#define NSEC 1000000000ULL
#define CANCEL_ALL 1u
#define CANCEL_FD 2u
#define CANCEL_ANY 4u
#define CANCEL_FD_FIXED 8u
#define CANCEL_USERDATA 16u
#define CANCEL_OP 32u

/* Whoever walks over the requests to cancel or complete some leaves alone: LINKWAIT (its chain's turn comes), ISSUING (a
 * thread is at it and completes it), DONE (being completed: that may sleep) and GONE (freed, but a walk stands on it). */
enum { RQ_LINKWAIT, RQ_DEFER, RQ_POLL, RQ_TIMEOUT, RQ_QUEUED, RQ_RUNNING, RQ_ISSUING, RQ_DONE, RQ_GONE };
struct iou_ring;
struct iou_req {
    struct iou_req *next, *prev;          /* ring->reqs: every live request */
    struct iou_req *link;                  /* the rest of its chain (IOSQE_IO_LINK) */
    struct iou_req *qnext;                 /* io-wq queue / drain queue */
    struct iou_req *lt, *lt_target;        /* IORING_OP_LINK_TIMEOUT pairing */
    struct iou_ring* ring;
    struct sqe sqe;
    uint32_t pid, worker;                  /* submitting process; tid of the worker running it */
    unsigned holds;                        /* walks that stand on it (walk_next) */
    uint8_t state, op, sflags, phase;
    bool multishot, cancelled, sel, issued, deferred;   /* deferred: to be issued by a worker of its process */
    bool finished;   /* a multishot poll posted its last CQE from a wake-up: the pump frees it */
    struct open_file *file, *file2;        /* pinned while the request lives */
    struct poll_hook hook; uint32_t events, wake_mask;   /* wake_mask: what a wake-up reported (IORING_OP_POLL_ADD) */
    struct iou_req *knext, *kprev; bool kicked;   /* ring->kick list: its file changed (or check now) */
    uint64_t deadline, interval, target; uint32_t repeats, tflags;
    uint64_t done;                         /* MSG_WAITALL progress */
    uint32_t bid, blen; uint16_t bindex; uint64_t baddr; struct buf_group* group;   /* the selected provided buffer (a reference), its place in a buffer ring */
    struct credentials* creds;             /* a registered personality, or its submitter's (keep_creds) */
    void* fx_handle; unsigned fx_count; volatile int32_t fx_fired;   /* abi3b: futex wait armed at submission (process.c) */
    uint64_t msg[7]; uint32_t msg_cap; bool msg_saved;               /* abi3b: recvmsg's msghdr, read at submission */
    uint64_t wa_total;                                               /* abi3b: MSG_WAITALL - recvmsg's total */
    bool child_wait;                                                 /* abi3b: an armed waitid, retried by pump on child events */
};
struct ovf { struct ovf* next; uint64_t user_data; int32_t res; uint32_t flags; uint64_t big[2]; bool timeout; };
struct rbuf { uint64_t addr, len, tag; };
struct buf_group {
    struct buf_group* next; unsigned refs; uint16_t bgid; bool ring; uint64_t charged;   /* refs: the ring's list, requests with one of its buffers */
    struct { uint64_t addr; uint32_t len; uint16_t bid; } *list; uint32_t first, count, capacity;   /* PROVIDE_BUFFERS */
    uint64_t ring_addr; uint32_t entries; uint16_t head;                                           /* PBUF_RING */
    struct memory_file* memory; uint64_t* pages; unsigned page_count;                               /* IOU_PBUF_RING_MMAP */
};
struct iou_wq { struct iou_wq* next; struct iou_ring* ring; uint32_t pid; unsigned blockers, idle; bool poller; struct iou_req *head, *tail; };
struct iou_ring {
    struct iou_ring* next_ring;
    unsigned refs; bool dead, disabled, restricted, evfd_async, sq_sleeping;
    uint32_t setup, sq_entries, cq_entries, cqe_size, sqe_size, array_off;
    struct memory_file *rmem, *smem; uint64_t *rpage, *spage; unsigned rpages, spages;
    uint32_t sq_head, cq_tail;
    uint32_t owner, issuer, submitter, sq_tid, sq_idle_ms, clock;   /* submitter: the thread that submits inline just now */
    uint32_t uid; uint64_t charged;         /* the user who made it, and what it holds of kernel memory (ring_charge) */
    struct iou_req* reqs; unsigned live, room, inflight, timeouts_by_count, child_waits; uint64_t cq_events;   /* room: requests charged for */
    struct iou_req *defer, *defer_tail;
    struct iou_req *ready, *ready_tail; bool issuing;   /* chain members to issue (no recursion) */
    struct iou_req *kick_head, *kick_tail; uint64_t next_timeout;   /* polls to retry; the earliest timeout */
    struct ovf *ovf, *ovf_tail; unsigned novf;
    struct ovf *dfr, *dfr_tail; unsigned ndfr; uint32_t enter_tid; bool flushing;   /* abi3b: IORING_SETUP_DEFER_TASKRUN completions */
    unsigned notify_hold; bool notify_owed; uint32_t notify_tid;   /* abi3b: pollers of this ring told once per batch of CQEs (notify_batch), and whose batch */
    struct open_file** files; uint64_t* file_tags; uint32_t nfiles, alloc_lo, alloc_hi, alloc_hint;
    struct rbuf* bufs; uint32_t nbufs; uint64_t locked;
    struct buf_group* groups;
    struct open_file* evfd;
    struct credentials** pers; uint32_t npers;
    struct iou_wq* wqs; uint32_t wq_max[2];
    uint64_t reg_allowed[4], op_allowed; uint8_t flags_allowed, flags_required;
    volatile unsigned fx_counter; unsigned fx_seen;   /* abi3b: futex waits fired by FUTEX_WAKE / completed by pump */
};
static struct iou_ring* rings;
static const struct object_operations ring_operations;
int iouring_disabled;              /* /proc/sys/kernel/io_uring_disabled: 0 on, 1 io_uring_group or CAP_SYS_ADMIN, 2 off */
int64_t iouring_group = -1;        /* /proc/sys/kernel/io_uring_group */

uint64_t task_yields(void);        /* process.c: changes when the task slept */
static uint64_t now_ns(void) { return native_clock_ns(); }
static inline volatile uint32_t* rp32(struct iou_ring* r, uint64_t off) { return (volatile uint32_t*)((uint8_t*)r->rpage[off >> 12] + (off & 4095)); }
static inline uint32_t ld(struct iou_ring* r, uint64_t off) { return __atomic_load_n(rp32(r, off), __ATOMIC_ACQUIRE); }
static inline void st(struct iou_ring* r, uint64_t off, uint32_t v) { __atomic_store_n(rp32(r, off), v, __ATOMIC_RELEASE); }
static void sq_flag(struct iou_ring* r, uint32_t bit, bool on) {
    if (on) __atomic_fetch_or(rp32(r, R_SQ_FLAGS), bit, __ATOMIC_SEQ_CST); else __atomic_fetch_and(rp32(r, R_SQ_FLAGS), ~bit, __ATOMIC_SEQ_CST);
}

/* ---- kernel memory of rings: counted for the user who made them, an eighth of the memory at most (Linux: memory cgroup) ---- */
#define PAGES_OF(bytes) (((uint64_t)(bytes) + 4095) & ~4095ULL)
static bool ring_charge(struct iou_ring* r, uint64_t bytes) {
    if (!object_charge(r->uid, USER_RINGS, bytes, memory_total_pages() * (4096 / 8))) return false;
    r->charged += bytes; return true;
}
static void ring_uncharge(struct iou_ring* r, uint64_t bytes) { object_uncharge(r->uid, USER_RINGS, bytes); r->charged -= bytes; }
static void* ring_alloc(struct iou_ring* r, uint64_t bytes) {
    if (!ring_charge(r, bytes)) return NULL;
    void* p = kalloc(bytes); if (!p) ring_uncharge(r, bytes);
    return p;
}
static void ring_free(struct iou_ring* r, void* p, uint64_t bytes) { if (p) { kfree(p, bytes); ring_uncharge(r, bytes); } }
#define CREDENTIAL_BYTES 4096   /* credentials_clone takes a page */
static struct credentials* creds_copy(struct iou_ring* r, struct credentials* from, int* error) {
    *error = -12; if (!ring_charge(r, CREDENTIAL_BYTES)) return NULL;
    struct credentials* c = credentials_clone(from, false, error); if (!c) ring_uncharge(r, CREDENTIAL_BYTES);
    return c;
}
static void creds_free(struct iou_ring* r, struct credentials* c) { credentials_destroy(c); ring_uncharge(r, CREDENTIAL_BYTES); }

/* ---- pinned regions (packet.c ring_setup) ---- */
static struct memory_file* region_alloc(uint64_t bytes, uint64_t** pages, unsigned* count) {
    uint64_t n = (bytes + 4095) / 4096;
    struct memory_file* file = memory_file_create(2); if (!file) return NULL;
    file->size = n * 4096; file->seals |= 16;   /* no hole punching: the pages stay pinned */
    uint64_t* list = kalloc(n * 8); if (!list) { memory_file_release(file); return NULL; }
    for (uint64_t i = 0; i < n; i++) {
        uint64_t frame = memory_file_page(file, i, true);
        if (!frame) { while (i--) page_free(list[i]); kfree(list, n * 8); memory_file_release(file); return NULL; }
        page_retain(frame); list[i] = (uint64_t)phys_to_virt(frame); memset((void*)list[i], 0, 4096);
    }
    *pages = list; *count = (unsigned)n; return file;
}
static void region_free(struct memory_file* file, uint64_t* pages, unsigned count) {
    if (!file) return;
    for (unsigned i = 0; i < count; i++) page_free(pages[i]);
    kfree(pages, (uint64_t)count * 8); memory_file_release(file);
}

/* ---- the request's file as a system-call descriptor (file_get): in the thread that runs it ---- */
struct open_file* iouring_fixed_file(uint64_t fd) {
    struct open_file** files = task_fixed_files(); uint32_t which = (uint32_t)fd - IOURING_FIXED_FD;
    return files && which < 2 ? files[which] : NULL;
}
/* A page that a call reached for while it kept the big lock needs memory or a FUSE daemon (kernel.c page_resolve_held): wait
 * for it here, where only the request itself is held. True: run the call again. */
static bool page_waited(int64_t res) {
    uint64_t page = task_starved(); if (!page) return false;
    task_set_starved(0);
    return res == -14 && user_touch(page & ~4095ULL, 1, page & 1);
}
/* A system call for a request (here and aio.c): its result. */
int64_t inner_call(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct registers r;
    do {
        memset(&r, 0, sizeof(r));
        r.rax = nr; r.rdi = a; r.rsi = b; r.rdx = c; r.r10 = d; r.r8 = e; r.r9 = f;
        r.cs = USER_CS; r.ss = USER_DS; r.flags = 0x202; r.vector = IOURING_SYSCALL_VECTOR;
        native_dispatch(&r);
    } while (page_waited((int64_t)r.rax));
    return (int64_t)r.rax;
}
#define sys inner_call
#define FX ((uint64_t)IOURING_FIXED_FD)

/* ---- CQ ---- */
static bool cq_write(struct iou_ring* r, uint64_t user_data, int32_t res, uint32_t flags, const uint64_t* big) {
    if (r->cq_tail - ld(r, R_CQ_HEAD) >= r->cq_entries) return false;
    uint64_t off = R_CQES + (uint64_t)(r->cq_tail & (r->cq_entries - 1)) * r->cqe_size;
    uint8_t* p = (uint8_t*)r->rpage[off >> 12] + (off & 4095);
    memcpy(p, &user_data, 8); memcpy(p + 8, &res, 4); memcpy(p + 12, &flags, 4);
    if (r->cqe_size == 32) { uint64_t zero[2] = {0, 0}; memcpy(p + 16, big ? big : zero, 16); }
    st(r, R_CQ_TAIL, ++r->cq_tail); return true;
}
static void flush_overflow(struct iou_ring* r) {
    while (r->ovf && cq_write(r, r->ovf->user_data, r->ovf->res, r->ovf->flags, r->ovf->big)) {
        struct ovf* o = r->ovf; r->ovf = o->next; if (!r->ovf) r->ovf_tail = NULL;
        r->novf--; ring_free(r, o, sizeof(*o));
    }
    if (!r->ovf && (ld(r, R_SQ_FLAGS) & SQ_CQ_OVERFLOW)) sq_flag(r, SQ_CQ_OVERFLOW, false);
}
static unsigned uring_wake;   /* > 0 while a CQE's own notifications run (Linux EPOLL_URING_WAKE) */
/* abi3b: a CQE tells the ring's pollers (poll/epoll/other rings, and polls on the ring's own fd) - once per batch while
 * a pump, a flush or a cancellation runs (Linux wakes the poll queue once per flush). Each notification walks every
 * hook on the ring: per CQE, n polls on the ring's own fd completing cost n^2 (liburing poll.t test_self_poll: 65536,
 * a 20 s soft lockup). The batch is its thread's: what the others post while that one sleeps (it closes a file) is told
 * at once. notify_release: true if it told them. */
static bool notify_batch(struct iou_ring* r) {   /* true: it is this thread's, until notify_release */
    if (r->notify_hold && r->notify_tid != task_tid()) return false;
    r->notify_tid = task_tid(); r->notify_hold++; return true;
}
static void notify_pollers(struct iou_ring* r) {
    if (r->notify_hold && r->notify_tid == task_tid()) { r->notify_owed = true; return; }
    uring_wake++; event_source_changed(r, 1); uring_wake--;
}
static bool notify_release(struct iou_ring* r, bool batch) {
    if (!batch || --r->notify_hold || !r->notify_owed) return false;
    r->notify_owed = false; uring_wake++; event_source_changed(r, 1); uring_wake--; return true;
}
static void flush_deferred(struct iou_ring* r);
static void post(struct iou_ring* r, uint64_t user_data, int32_t res, uint32_t flags, bool timeout) {
    if (!r->refs) return;   /* it is being torn down (ring_put): nobody reads it any more */
    unsigned cap = r->cq_entries * 4 > OVERFLOW_MAX ? r->cq_entries * 4 : OVERFLOW_MAX;   /* bounded kernel memory per ring */
    if ((r->setup & SETUP_DEFER_TASKRUN) && r->enter_tid != task_tid() && !r->dead) {
        /* abi3b: Linux DEFER_TASKRUN - a completion outside the issuer's io_uring_enter becomes local task work: the CQE
         * waits for the next io_uring_enter(GETEVENTS) (flush_deferred); waiters, pollers and the eventfd learn of it now */
        struct ovf* o = r->ndfr < cap ? ring_alloc(r, sizeof(*o)) : NULL;
        if (o) {
            o->user_data = user_data; o->res = res; o->flags = flags; o->timeout = timeout; o->next = NULL;
            if (r->dfr_tail) r->dfr_tail->next = o; else r->dfr = o;
            r->dfr_tail = o; r->ndfr++;
            if (r->setup & SETUP_TASKRUN_FLAG) sq_flag(r, SQ_TASKRUN, true);
            task_wake_channel(r); notify_pollers(r);
            if (r->evfd && !(ld(r, R_CQ_FLAGS) & 1)) { struct event_counter* c = fd_counter(r->evfd); if (c) { uring_wake++; counter_signal(c); uring_wake--; } }
            return;
        }
        flush_deferred(r);   /* no room to keep it: posted at once, after the ones that wait already */
    }
    if (r->ovf) flush_overflow(r);
    if (r->ovf || !cq_write(r, user_data, res, flags, NULL)) {
        struct ovf* o = r->novf < cap ? ring_alloc(r, sizeof(*o)) : NULL;
        if (!o) __atomic_fetch_add(rp32(r, R_CQ_OVERFLOW), 1, __ATOMIC_SEQ_CST);
        else {
            o->user_data = user_data; o->res = res; o->flags = flags;
            if (r->ovf_tail) r->ovf_tail->next = o; else r->ovf = o;
            r->ovf_tail = o; r->novf++; sq_flag(r, SQ_CQ_OVERFLOW, true);
        }
    }
    if (!timeout) r->cq_events++;
    task_wake_channel(r); notify_pollers(r);
    if (r->evfd && !r->flushing && !(ld(r, R_CQ_FLAGS) & 1) && (!r->evfd_async || r->submitter != task_tid())) {   /* IORING_REGISTER_EVENTFD_ASYNC: not what completes inline */
        struct event_counter* c = fd_counter(r->evfd); if (c) { uring_wake++; counter_signal(c); uring_wake--; }
    }
}
/* abi3b: the deferred completions of a DEFER_TASKRUN ring into the CQ, in order (the issuer's io_uring_enter(GETEVENTS)) */
static void flush_deferred(struct iou_ring* r) {
    if (!r->dfr) return;
    uint32_t saved = r->enter_tid; r->enter_tid = task_tid(); r->flushing = true; bool batch = notify_batch(r);
    while (r->dfr) {
        struct ovf* o = r->dfr; r->dfr = o->next; if (!r->dfr) r->dfr_tail = NULL;
        r->ndfr--; post(r, o->user_data, o->res, o->flags, o->timeout); ring_free(r, o, sizeof(*o));
    }
    notify_release(r, batch); r->flushing = false; r->enter_tid = saved;
    if (r->setup & SETUP_TASKRUN_FLAG) sq_flag(r, SQ_TASKRUN, false);
}

/* ---- requests ---- */
static void ring_get(struct iou_ring* r) { r->refs++; }
static void kick(struct iou_req* q) {
    struct iou_ring* r = q->ring;
    /* abi3b: a DEFER_TASKRUN ring's request woke up: task work pending for its issuer (Linux sets IORING_SQ_TASKRUN at
     * the wake-up; liburing defer-taskrun.t test_flag); pump clears it once nothing waits */
    if ((r->setup & SETUP_DEFER_TASKRUN) && (r->setup & SETUP_TASKRUN_FLAG)) sq_flag(r, SQ_TASKRUN, true);
    if (!q->kicked) {
        q->kicked = true; q->knext = NULL; q->kprev = r->kick_tail;
        if (r->kick_tail) r->kick_tail->knext = q; else r->kick_head = q;
        r->kick_tail = q;
    }
    task_wake_channel(r);
}
static void unkick(struct iou_req* q) {
    if (!q->kicked) return;
    struct iou_ring* r = q->ring; q->kicked = false;
    if (q->kprev) q->kprev->knext = q->knext; else r->kick_head = q->knext;
    if (q->knext) q->knext->kprev = q->kprev; else r->kick_tail = q->kprev;
    q->knext = q->kprev = NULL;
}
static uint32_t poll_mask(struct iou_req* q);
static void post_more(struct iou_req* q, int32_t res, uint32_t cflags);
static unsigned notify_depth;
static void hook_notify(struct poll_hook* h) {
    struct iou_req* q = (struct iou_req*)((char*)h - __builtin_offsetof(struct iou_req, hook)); struct iou_ring* r = q->ring;
    if (q->finished) return;
    if (q->op == OP_POLL_ADD && q->state == RQ_POLL && q->multishot && uring_wake) q->multishot = false;   /* triggered by its own
        ring's CQ notification: one shot (io_poll_wake EPOLL_URING_WAKE), else every CQE would trigger the next */
    if (q->op == OP_POLL_ADD && q->state == RQ_POLL && !notify_depth) {
        uint32_t mask = fd_ready(q->file) & poll_mask(q);
        /* kabi3 r3: a wake-up its events do not match is ignored (Linux io_poll_wake: `mask && !(mask & poll->events)`).
         * It used to kick the request anyway, and pump() - an io-wq poller on another CPU - then read the file's
         * readiness later, after the next event had already posted its own CQE here: a duplicate multishot CQE
         * (/bin/kabi3 test_uring_poll on 4 CPUs: the POLL_REMOVE's CQE seemed late, 2 of 8 runs). */
        if (!mask) return;
        if (q->multishot) {
            notify_depth++; unkick(q);   /* kabi3 r3: this CQE answers any earlier wake-up still queued for pump() */
            if (!r->ovf && r->cq_tail - ld(r, R_CQ_HEAD) < r->cq_entries) { post_more(q, (int32_t)mask, 0); notify_depth--; return; }
            post(r, q->sqe.user_data, (int32_t)mask, 0, false); q->finished = true;   /* CQ full: the last CQE (overflow), no MORE */
            notify_depth--; kick(q); return;
        }
        q->wake_mask |= mask;
    }
    kick(q);
}
#define REQ_STEP 32u   /* requests are charged for in steps */
static void timeout_armed(struct iou_ring* r, uint64_t deadline) { if (deadline && deadline < r->next_timeout) r->next_timeout = deadline; }
static void ring_put(struct iou_ring* r);
static void req_unlink_wq(struct iou_req* q);
static void buf_done(struct iou_req* q);
void task_futex_async_disarm(void* handle, unsigned count);   /* process.c (abi3b) */
int task_futex_async_arm(unsigned count, const uint64_t* address, const uint32_t* value, const bool* private_word, uint32_t mask,
                         void* channel, volatile unsigned* counter, volatile int32_t* fired, void** handle);
static void req_remove(struct iou_req* q) {
    if (q->prev) q->prev->next = q->next; else q->ring->reqs = q->next;
    if (q->next) q->next->prev = q->prev;
    kfree(q, sizeof(*q));
}
/* First nobody finds the request any more, then its files go: the last reference of one is closed here, and that may sleep
 * (and it may be the ring's own: a poll on the ring's fd, whose release cancels every request). */
static void req_free(struct iou_req* q) {
    struct iou_ring* r = q->ring; struct open_file *file = q->file, *file2 = q->file2; struct credentials* creds = q->creds;
    q->state = RQ_GONE; q->file = q->file2 = NULL; q->creds = NULL;
    if (q->fx_handle) { task_futex_async_disarm(q->fx_handle, q->fx_count); q->fx_handle = NULL; }   /* abi3b */
    if (q->child_wait) { q->child_wait = false; r->child_waits--; }
    if (q->hook.linked) event_hook_remove(&q->hook);
    unkick(q); buf_done(q);
    if (q->target) r->timeouts_by_count--;
    if (q->lt) { q->lt->lt_target = NULL; q->lt = NULL; }
    if (q->lt_target) { q->lt_target->lt = NULL; q->lt_target = NULL; }
    if (q->issued) r->inflight--;
    if (!q->holds) req_remove(q);
    if (!--r->live && r->room > REQ_STEP) { ring_uncharge(r, (uint64_t)(r->room - REQ_STEP) * sizeof(*q)); r->room = REQ_STEP; }
    if (creds) creds_free(r, creds);
    if (file) fd_unpin(file);
    if (file2) fd_unpin(file2);
    ring_put(r);
}
/* A walk that completes requests on its way, which may sleep and free others meanwhile: it holds the one it stands on, whose
 * place in the list then stays. The caller holds the ring. Requests that come meanwhile are put before it. */
static struct iou_req* walk_first(struct iou_ring* r) { if (r->reqs) r->reqs->holds++; return r->reqs; }
static void walk_end(struct iou_req* q) { if (!--q->holds && q->state == RQ_GONE) req_remove(q); }
static struct iou_req* walk_next(struct iou_req* q) { struct iou_req* next = q->next; if (next) next->holds++; walk_end(q); return next; }
static bool at_rest(const struct iou_req* q) { return q->state != RQ_LINKWAIT && q->state < RQ_ISSUING; }
static bool futex_fired(const struct iou_req* q) { return q->fx_handle && q->fx_fired >= 0; }   /* abi3b: FUTEX_WAKE counted it: it completes (pump), nobody cancels it */
static void issue(struct iou_req* q);
static void drain_check(struct iou_ring* r);
static void issue_later(struct iou_req* q) {
    struct iou_ring* r = q->ring; q->qnext = NULL; q->state = RQ_ISSUING;
    if (!q->issued) { q->issued = true; r->inflight++; }   /* a drain waits for it, too */
    if (r->ready_tail) r->ready_tail->qnext = q; else r->ready = q;
    r->ready_tail = q;
}
static void issue_ready(struct iou_ring* r) {   /* the outermost caller issues what completions queued */
    if (r->issuing) return;
    r->issuing = true;
    while (r->ready) { struct iou_req* q = r->ready; r->ready = q->qnext; if (!r->ready) r->ready_tail = NULL; q->qnext = NULL; issue(q); }
    r->issuing = false;
}
static void buf_recycle(struct iou_req* q);
/* Cancel the rest of a broken chain: every request posts -ECANCELED. */
static void cancel_chain_quiet(struct iou_req* q, bool quiet) {
    for (struct iou_req* member = q; member; member = member->link) member->state = RQ_DONE;
    while (q) {
        struct iou_req* next = q->link; q->link = NULL;
        if (q->lt) { struct iou_req* lt = q->lt; q->lt = NULL; lt->lt_target = NULL; if (!quiet) post(q->ring, lt->sqe.user_data, -125, 0, true); req_free(lt); }
        if (!quiet) post(q->ring, q->sqe.user_data, -125, 0, q->op == OP_TIMEOUT || q->op == OP_LINK_TIMEOUT);
        req_free(q); q = next;
    }
}
static void cancel_chain(struct iou_req* q) { cancel_chain_quiet(q, false); }
static void poll_disarm_early(struct iou_req* q) { if (q->hook.linked) event_hook_remove(&q->hook); }
/* A request finished: its CQE (unless IOSQE_CQE_SKIP_SUCCESS hides a success), then its chain goes on or breaks. */
static void complete(struct iou_req* q, int32_t res, uint32_t cflags, bool failed) {
    struct iou_ring* r = q->ring; q->state = RQ_DONE;
    if (q->sel) { if (res < 0) buf_recycle(q); else cflags |= CQE_F_BUFFER | q->bid << 16; buf_done(q); }
    if (res < 0 && !(q->op == OP_TIMEOUT && res == -62 && (q->tflags & 32u)) && !(q->op == OP_LINK_TIMEOUT && res == -62)) failed = true;   /* IORING_TIMEOUT_ETIME_SUCCESS */
    if (q->cancelled && res >= 0) failed = true;
    bool quiet_links = failed && (q->sflags & SQE_CQE_SKIP_SUCCESS);   /* REQ_F_SKIP_LINK_CQES */
    if (!((q->sflags & SQE_CQE_SKIP_SUCCESS) && !failed))
        post(r, q->sqe.user_data, res, cflags, q->op == OP_TIMEOUT || q->op == OP_LINK_TIMEOUT);
    if (q->lt) {   /* the request beat its linked timeout */
        struct iou_req* lt = q->lt; q->lt = NULL; lt->lt_target = NULL;
        if (!(lt->sflags & SQE_CQE_SKIP_SUCCESS)) post(r, lt->sqe.user_data, -125, 0, true);   /* (io_req_queue_tw_complete keeps CQE_SKIP) */
        req_free(lt);
    }
    struct iou_req* next = q->link; bool stop = failed && !(q->sflags & SQE_IO_HARDLINK);
    q->link = NULL; ring_get(r);
    if (next && !stop) issue_later(next);   /* before the request goes: a drain must not start in between */
    req_free(q);
    if (next && stop) cancel_chain_quiet(next, quiet_links);
    drain_check(r); issue_ready(r); ring_put(r);
}
static void post_more(struct iou_req* q, int32_t res, uint32_t cflags);
/* A multishot result: a CQE with IORING_CQE_F_MORE while the CQ has room, else the request ends with it (its CQE goes
 * to the overflow list). Returns true while the request still exists. */
static bool mshot_post(struct iou_req* q, int32_t res, uint32_t cflags) {
    struct iou_ring* r = q->ring;
    if (!r->ovf && r->cq_tail - ld(r, R_CQ_HEAD) < r->cq_entries) { post_more(q, res, cflags); return true; }
    poll_disarm_early(q); complete(q, res, cflags, false); return false;
}
/* A multishot request posts a CQE and stays (IORING_CQE_F_MORE). */
static void post_more(struct iou_req* q, int32_t res, uint32_t cflags) {
    if (q->sel) { cflags |= CQE_F_BUFFER | q->bid << 16; buf_done(q); }
    post(q->ring, q->sqe.user_data, res, cflags | CQE_F_MORE, q->op == OP_TIMEOUT);
}

/* ---- provided buffers ---- */
static struct buf_group* group_find(struct iou_ring* r, uint16_t bgid) {
    for (struct buf_group* g = r->groups; g; g = g->next) if (g->bgid == bgid) return g;
    return NULL;
}
static void group_put(struct iou_ring* r, struct buf_group* g) {
    if (--g->refs) return;
    if (g->list) kfree(g->list, (uint64_t)g->capacity * sizeof(g->list[0]));
    region_free(g->memory, g->pages, g->page_count);
    ring_uncharge(r, g->charged); kfree(g, sizeof(*g));
}
static struct buf_group* group_new(struct iou_ring* r, uint16_t bgid) {
    struct buf_group* g = ring_alloc(r, sizeof(*g)); if (!g) return NULL;
    g->bgid = bgid; g->refs = 1; g->charged = sizeof(*g); g->next = r->groups; r->groups = g; return g;
}
static void group_drop(struct iou_ring* r, struct buf_group* g) {   /* a request that holds one of its buffers keeps it a while longer */
    for (struct buf_group** link = &r->groups; *link; link = &(*link)->next) if (*link == g) { *link = g->next; break; }
    group_put(r, g);
}
static int group_room(struct iou_ring* r, struct buf_group* g, uint32_t more) {   /* for `more` buffers after the last one: compact or grow */
    if (g->first + g->count + more <= g->capacity) return 0;
    if (g->count + more <= g->capacity / 2) { for (uint32_t i = 0; i < g->count; i++) g->list[i] = g->list[g->first + i]; g->first = 0; return 0; }
    uint32_t capacity = 16; while (capacity < 2 * (g->count + more)) capacity *= 2;
    uint64_t bytes = (uint64_t)capacity * sizeof(g->list[0]), old = (uint64_t)g->capacity * sizeof(g->list[0]);
    void* list = ring_alloc(r, bytes); if (!list) return -12;
    if (g->list) { memcpy(list, &g->list[g->first], (uint64_t)g->count * sizeof(g->list[0])); ring_free(r, g->list, old); }
    g->charged += bytes - old; g->list = list; g->capacity = capacity; g->first = 0; return 0;
}
static uint8_t* group_page(struct buf_group* g, uint64_t off) { return (uint8_t*)g->pages[off >> 12] + (off & 4095); }
static int ring_entry(struct buf_group* g, uint32_t index, uint64_t* addr, uint32_t* len, uint16_t* bid) {
    uint64_t off = (uint64_t)(index & (g->entries - 1)) * 16; uint8_t entry[16];
    if (g->memory) memcpy(entry, group_page(g, off), 16);
    else if (copy_from_user(entry, (const void*)(g->ring_addr + off), 16)) return -14;
    memcpy(addr, entry, 8); memcpy(len, entry + 8, 4); memcpy(bid, entry + 12, 2); return 0;
}
static int ring_tail(struct buf_group* g, uint16_t* tail) {
    if (g->memory) { *tail = __atomic_load_n((volatile uint16_t*)group_page(g, 14), __ATOMIC_ACQUIRE); return 0; }
    if (copy_from_user(tail, (const void*)(g->ring_addr + 14), 2)) return -14;
    __atomic_thread_fence(__ATOMIC_ACQUIRE); return 0;
}
/* IOSQE_BUFFER_SELECT: the group's next buffer (committed when the request succeeds, given back otherwise). */
static int buf_select(struct iou_req* q, uint64_t* addr, uint32_t* len) {
    struct buf_group* g = group_find(q->ring, q->sqe.buf_index); if (!g) return -105;
    if (!g->ring) {
        if (!g->count) return -105;
        q->baddr = g->list[g->first].addr; q->blen = g->list[g->first].len; q->bid = g->list[g->first].bid;
        g->first++; g->count--;
    } else {
        uint16_t tail; if (ring_tail(g, &tail)) return -14;
        if (tail == g->head) return -105;
        uint16_t bid; int e = ring_entry(g, g->head, &q->baddr, &q->blen, &bid); if (e) return e;
        q->bid = bid; q->bindex = g->head++;
    }
    q->group = g; g->refs++; q->sel = true;
    if (!*len || *len > q->blen) *len = q->blen;
    *addr = q->baddr; return 0;
}
static void buf_done(struct iou_req* q) {
    struct buf_group* g = q->group; q->sel = false; q->group = NULL; if (g) group_put(q->ring, g);
}
static void buf_recycle(struct iou_req* q) {   /* the request did not use it: it is the group's next one again */
    struct buf_group* g = q->group;
    if (g && g->ring) { if (g->head == (uint16_t)(q->bindex + 1)) g->head--; }   /* others took the ones after it meanwhile: it is used up (as by a Linux io-wq worker) */
    else if (g && (g->first || !group_room(q->ring, g, 1))) {
        if (g->first) g->first--;
        else for (uint32_t i = g->count; i > 0; i--) g->list[i] = g->list[i - 1];
        g->list[g->first].addr = q->baddr; g->list[g->first].len = q->blen; g->list[g->first].bid = (uint16_t)q->bid; g->count++;
    }
    buf_done(q);
}
static int64_t provide_buffers(struct iou_ring* r, const struct sqe* s, bool remove) {
    uint32_t nbufs = (uint32_t)s->fd; uint16_t bgid = s->buf_index;
    if (!nbufs || nbufs > 65536) return -22;
    struct buf_group* g = group_find(r, bgid);
    if (remove) {
        if (s->off || s->addr || s->len || s->file_index) return -22;
        if (!g || g->ring) return g ? -22 : -2;
        uint32_t n = nbufs < g->count ? nbufs : g->count;
        g->count -= n; return n;   /* (from the tail, as Linux's __io_remove_buffers takes them off the list) */
    }
    if (s->off > 0xFFFF || !s->len || s->len > 0x7FFFFFFF) return -22;
    if (s->off + nbufs > 0x10000) return -22;
    if ((uint64_t)s->len * nbufs / nbufs != s->len || s->addr + (uint64_t)s->len * nbufs < s->addr) return -22;
    if (!user_range(s->addr, (uint64_t)s->len * nbufs)) return -14;   /* (looked at when used, as on Linux: it may be terabytes) */
    if (!g && !(g = group_new(r, bgid))) return -12;
    if (g->ring) return -22;
    if (g->count + nbufs > 65536) return -28;
    if (group_room(r, g, nbufs)) return -12;
    for (uint32_t i = 0; i < nbufs; i++) {
        uint32_t at = g->first + g->count + i;
        g->list[at].addr = s->addr + (uint64_t)s->len * i; g->list[at].len = s->len; g->list[at].bid = (uint16_t)(s->off + i);
    }
    g->count += nbufs; return 0;
}

/* ---- registered files ---- */
static bool is_ring(struct open_file* f) { return fd_object(f, &ring_operations) != NULL; }
static void file_slot_set(struct iou_ring* r, uint32_t slot, struct open_file* f, uint64_t tag) {
    struct open_file* old = r->files[slot]; uint64_t old_tag = r->file_tags ? r->file_tags[slot] : 0;
    r->files[slot] = f; if (r->file_tags) r->file_tags[slot] = tag;
    if (!old) return;
    fd_unpin(old);   /* the last reference closes the file, which may sleep: the table may be another one afterwards */
    if (old_tag) post(r, old_tag, 0, 0, true);
}
static int file_alloc_slot(struct iou_ring* r) {
    uint32_t lo = r->alloc_lo, hi = r->alloc_hi ? r->alloc_hi : r->nfiles;
    if (hi > r->nfiles) hi = r->nfiles;
    if (r->alloc_hint < lo || r->alloc_hint >= hi) r->alloc_hint = lo;
    for (uint32_t n = 0, i = r->alloc_hint; n < hi - lo; n++, i = i + 1 >= hi ? lo : i + 1)
        if (!r->files[i]) { r->alloc_hint = i + 1; return (int)i; }
    return -23;   /* ENFILE */
}
/* A descriptor the request created goes into the registered table instead (file_index; IORING_FILE_INDEX_ALLOC). */
static int64_t install_direct(struct iou_ring* r, int64_t fd, uint32_t file_index) {
    if (fd < 0 || !file_index) return fd;
    struct open_file* f = fd_peek((uint64_t)fd); if (!f) return -9;
    fd_pin(f); fd_close((uint64_t)fd);
    int slot = !r->files ? (file_index == FILE_INDEX_ALLOC ? -23 : -6) :
               file_index == FILE_INDEX_ALLOC ? file_alloc_slot(r) : file_index - 1 < r->nfiles ? (int)(file_index - 1) : -22;
    if (slot < 0) { fd_unpin(f); return slot; }
    file_slot_set(r, (uint32_t)slot, f, 0);
    return file_index == FILE_INDEX_ALLOC ? slot : 0;
}
static void files_free(struct iou_ring* r) {   /* the table is out of sight before the files go: closing one may sleep */
    struct open_file** files = r->files; uint64_t* tags = r->file_tags; uint32_t n = r->nfiles;
    r->files = NULL; r->file_tags = NULL; r->nfiles = r->alloc_lo = r->alloc_hi = r->alloc_hint = 0;
    for (uint32_t i = 0; i < n; i++) if (files[i]) { fd_unpin(files[i]); if (tags && tags[i]) post(r, tags[i], 0, 0, true); }
    ring_free(r, files, (uint64_t)n * 8); ring_free(r, tags, (uint64_t)n * 8);
}
/* fds[i]: -1 empty, -2 (IORING_REGISTER_FILES_SKIP) unchanged in an update. */
static int64_t files_update(struct iou_ring* r, uint32_t offset, uint64_t fds, uint64_t tags, uint32_t count) {
    if (!r->files) return -6;
    if (offset == FILE_INDEX_ALLOC) {
        int64_t done = 0;
        for (; done < count; done++) {
            int32_t fd; if (copy_from_user(&fd, (const void*)(fds + done * 4ULL), 4)) return done ? done : -14;
            struct open_file* f = fd_peek((uint64_t)(int64_t)fd); if (!f) return done ? done : -9;
            if (is_ring(f)) return done ? done : -9;
            int slot = file_alloc_slot(r); if (slot < 0) return done ? done : slot;
            if (uput32(fds + done * 4ULL, (uint32_t)slot)) return done ? done : -14;
            fd_pin(f); file_slot_set(r, (uint32_t)slot, f, 0);
        }
        return done;
    }
    if (offset >= r->nfiles || count > r->nfiles - offset) return -22;
    int64_t done = 0;
    for (; done < count; done++) {
        int32_t fd; uint64_t tag = 0;
        if (offset + done >= r->nfiles) return done;   /* the table went while a file was being closed */
        if (copy_from_user(&fd, (const void*)(fds + done * 4ULL), 4)) return done ? done : -14;
        if (tags && copy_from_user(&tag, (const void*)(tags + done * 8ULL), 8)) return done ? done : -14;
        if (fd == -2) continue;
        if (fd == -1) { if (tag) return done ? done : -22; file_slot_set(r, offset + done, NULL, 0); continue; }
        struct open_file* f = fd_peek((uint64_t)(int64_t)fd); if (!f) return done ? done : -9;
        if (is_ring(f)) return done ? done : -9;
        fd_pin(f); file_slot_set(r, offset + done, f, tag);
    }
    return done;
}
static int64_t files_register(struct iou_ring* r, uint64_t fds, uint32_t count, uint64_t tags, bool sparse) {
    if (r->files) return -16;
    if (!count || count > (1u << 20)) return -22;
    if (count > task_rlimit_soft(7)) return -24;
    uint64_t bytes = (uint64_t)count * 8; int64_t e = 0; uint32_t n = 0;
    struct open_file** files = ring_alloc(r, bytes); uint64_t* file_tags = files && tags ? ring_alloc(r, bytes) : NULL;
    if (!files || (tags && !file_tags)) { ring_free(r, files, bytes); return -12; }
    for (; n < count && !sparse && fds; n++) {
        int32_t fd; uint64_t tag = 0;
        if (copy_from_user(&fd, (const void*)(fds + n * 4ULL), 4) || (tags && copy_from_user(&tag, (const void*)(tags + n * 8ULL), 8))) { e = -14; break; }
        if (fd == -1) { if (tag) { e = -22; break; } continue; }
        struct open_file* f = fd_peek((uint64_t)(int64_t)fd); if (!f || is_ring(f)) { e = -9; break; }
        fd_pin(f); files[n] = f; if (tags) file_tags[n] = tag;
    }
    if (e) {
        while (n--) if (files[n]) fd_unpin(files[n]);
        ring_free(r, files, bytes); ring_free(r, file_tags, bytes); return e;
    }
    r->files = files; r->file_tags = file_tags; r->nfiles = count; r->alloc_lo = r->alloc_hint = 0; r->alloc_hi = count;
    return 0;
}

/* ---- registered buffers ---- */
static void bufs_free(struct iou_ring* r) {
    for (uint32_t i = 0; i < r->nbufs; i++) if (r->bufs[i].tag) post(r, r->bufs[i].tag, 0, 0, true);
    ring_free(r, r->bufs, (uint64_t)r->nbufs * sizeof(struct rbuf));
    r->bufs = NULL; r->nbufs = 0; r->locked = 0;
}
static int buf_check(uint64_t base, uint64_t len, uint64_t* pages) {   /* the caller asks memlock_ok, then faults the pages in */
    *pages = 0;
    if (!base) return len ? -14 : 0;
    if (!len || len > (1ULL << 30) || !user_range(base, len)) return -14;
    *pages = ((base + len + 4095) >> 12) - (base >> 12); return 0;
}
static bool memlock_ok(struct iou_ring* r, uint64_t pages) {
    if (credentials_capable(credentials_current(), NULL, 14)) return true;   /* CAP_IPC_LOCK */
    uint64_t limit = task_rlimit_soft(8); return limit == ~0ULL || (r->locked + pages) * 4096 <= limit;
}
static int64_t bufs_register(struct iou_ring* r, uint64_t iovs, uint32_t count, uint64_t tags, bool sparse) {
    if (r->bufs) return -16;
    if (!count || count > (1u << 14)) return -22;
    struct rbuf* b = ring_alloc(r, (uint64_t)count * sizeof(*b)); if (!b) return -12;
    uint64_t locked = 0;
    for (uint32_t i = 0; i < count && !sparse; i++) {
        uint64_t v[2], tag = 0, pages; int e = copy_from_user(v, (const void*)(iovs + i * 16ULL), 16) ? -14 : 0;
        if (!e && tags && copy_from_user(&tag, (const void*)(tags + i * 8ULL), 8)) e = -14;
        if (!e) e = buf_check(v[0], v[1], &pages);
        if (!e && !v[0] && tag) e = -22;
        if (!e && !memlock_ok(r, locked + pages)) e = -12;
        if (!e && v[0] && !accessible(v[0], v[1], true)) e = -14;   /* (Linux pins them) */
        if (e) { ring_free(r, b, (uint64_t)count * sizeof(*b)); return e; }
        b[i].addr = v[0]; b[i].len = v[1]; b[i].tag = tag; locked += pages;
    }
    r->bufs = b; r->nbufs = count; r->locked = locked; return 0;
}
static int64_t bufs_update(struct iou_ring* r, uint32_t offset, uint64_t iovs, uint64_t tags, uint32_t count) {
    if (!r->bufs) return -6;
    if (offset >= r->nbufs || count > r->nbufs - offset) return -22;
    int64_t done = 0;
    for (; done < count; done++) {
        uint64_t v[2], tag = 0, pages;
        if (copy_from_user(v, (const void*)(iovs + done * 16ULL), 16)) return done ? done : -14;
        if (tags && copy_from_user(&tag, (const void*)(tags + done * 8ULL), 8)) return done ? done : -14;
        int e = buf_check(v[0], v[1], &pages); if (e) return done ? done : e;
        if (!v[0] && tag) return done ? done : -22;
        struct rbuf* b = &r->bufs[offset + done];
        uint64_t old = b->addr ? ((b->addr + b->len + 4095) >> 12) - (b->addr >> 12) : 0;
        if (pages > old && !memlock_ok(r, pages - old)) return done ? done : -12;
        if (v[0] && !accessible(v[0], v[1], true)) return done ? done : -14;
        if (b->tag) post(r, b->tag, 0, 0, true);
        r->locked = r->locked - old + pages; b->addr = v[0]; b->len = v[1]; b->tag = tag;
    }
    return done;
}

/* ---- poll and timeouts ---- */
static uint32_t poll_mask(struct iou_req* q) { return q->events | 0x18; }   /* POLLERR | POLLHUP always */
/* Wait for the file to change: its event hook puts the request on the ring's kick list (hook_notify), which the pump
 * of the request's process works through. The pump takes a request off the list before an attempt, so a change during
 * the attempt still counts and a level-ready file that keeps answering -EAGAIN does not spin; a first arm retries once
 * at once when the file is ready already (it changed before the hook existed). */
static void poll_hook_arm(struct iou_req* q, uint32_t events) {
    q->events = events; q->state = RQ_POLL;
    if (!q->hook.linked) { q->hook.notify = hook_notify; event_hook_add(&q->hook, fd_event_source(q->file), q->ring); }
}
static void poll_arm(struct iou_req* q, uint32_t events) {
    bool first = !q->hook.linked;
    poll_hook_arm(q, events);
    if (first && (fd_ready(q->file) & poll_mask(q))) kick(q);
}
static void poll_disarm(struct iou_req* q) { if (q->hook.linked) event_hook_remove(&q->hook); }
static int timespec_ns(uint64_t address, uint64_t* value) {
    int64_t ts[2];
    if (!address || !accessible(address, 16, false) || copy_from_user(ts, (const void*)address, 16)) return -14;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= (int64_t)NSEC) return -22;
    *value = (uint64_t)ts[0] > (~0ULL - (uint64_t)ts[1]) / NSEC ? ~0ULL : (uint64_t)ts[0] * NSEC + (uint64_t)ts[1];
    return 0;
}
#define T_ABS 1u
#define T_UPDATE 2u
#define T_BOOTTIME 4u
#define T_REALTIME 8u
#define T_LINK_UPDATE 16u
#define T_ETIME_SUCCESS 32u
#define T_MULTISHOT 64u
static uint64_t deadline_for(uint64_t value, uint32_t flags) {
    uint64_t now = now_ns();
    if (!(flags & T_ABS)) return value > ~0ULL - now ? ~0ULL : now + value;
    if (flags & T_REALTIME) { uint64_t rt = native_realtime_ns(); return value > rt ? now + (value - rt) : now; }
    return value;   /* CLOCK_MONOTONIC / CLOCK_BOOTTIME (one clock here) */
}
static void timeout_fire(struct iou_req* q) {
    if (q->op == OP_LINK_TIMEOUT) {   /* cancel the request it guards, then report -ETIME */
        struct iou_req* t = q->lt_target; q->lt_target = NULL; q->state = RQ_ISSUING;   /* completing that one may sleep: this one is ours */
        /* abi3b: Linux io_req_task_link_timeout reports io_try_cancel's result when it is not 0 - the waitid and futex
         * cancel paths return how many they cancelled (1): liburing waitid.t test_noexit; a futex wait that was woken
         * already is not cancelled any more (-ENOENT) and completes by itself */
        int32_t res = !t ? -62 : futex_fired(t) ? -2 : t->op == OP_WAITID || t->op == OP_FUTEX_WAIT || t->op == OP_FUTEX_WAITV ? 1 : -62;
        if (t) {
            t->lt = NULL;
            if (t->state == RQ_RUNNING || t->state == RQ_ISSUING) { t->cancelled = true; if (t->worker) task_io_worker_zap(t->worker); }   /* a thread is running it: that one completes it (settle) */
            else if (at_rest(t) && !futex_fired(t)) { poll_disarm(t); req_unlink_wq(t); complete(t, -125, 0, true); }
        }
        complete(q, res, 0, false); return;   /* (not a failure: CQE_SKIP_SUCCESS hides it, io_req_task_link_timeout) */
    }
    if (q->multishot && (!q->repeats || --q->repeats)) {
        post_more(q, -62, 0); q->deadline = deadline_for(q->interval, q->tflags & ~T_ABS); timeout_armed(q->ring, q->deadline); return;
    }
    complete(q, -62, 0, !(q->tflags & T_ETIME_SUCCESS));
}

/* ---- io-wq workers and the poller ---- */
static struct iou_wq* wq_get(struct iou_ring* r, uint32_t pid) {
    for (struct iou_wq* w = r->wqs; w; w = w->next) if (w->pid == pid) return w;
    struct iou_wq* w = ring_alloc(r, sizeof(*w)); if (!w) return NULL;
    w->ring = r; w->pid = pid; w->next = r->wqs; r->wqs = w; return w;
}
static void worker_main(void* argument);
static void execute(struct iou_req* q);
static int prep_files(struct iou_req* q);
static int spawn(struct iou_wq* w, bool poller) {
    char name[16] = "iou-wrk-"; char digits[12]; uint_to_str(w->pid, digits); strncpy(name + 8, digits, 7);
    if (poller) w->poller = true; else w->blockers++;
    ring_get(w->ring);
    int e = task_io_worker(worker_main, (void*)((uintptr_t)w | (poller ? 1 : 0)), name, !poller);
    if (e < 0) { if (poller) w->poller = false; else w->blockers--; ring_put(w->ring); }
    return e < 0 ? e : 0;
}
static void req_unlink_wq(struct iou_req* q) {
    if (q->state != RQ_QUEUED) return;
    struct iou_wq* w = wq_get(q->ring, q->pid); if (!w) return;
    for (struct iou_req** link = &w->head; *link; link = &(*link)->qnext)
        if (*link == q) { *link = q->qnext; if (w->tail == q) { w->tail = NULL; for (struct iou_req* p = w->head; p; p = p->qnext) w->tail = p; } break; }
    q->qnext = NULL;
}
/* Whose identity a request runs with (Linux io_init_req, io_prep_async_work): a registered personality, else its
 * submitter's. The submitter issues a request itself; before the request waits for its chain, a drain, its file or a
 * worker it takes a copy of the submitter's credentials (user, capabilities, Landlock domain) along, because from then
 * on any thread may run it. */
static int keep_creds(struct iou_req* q) {
    int error = 0; if (!q->creds) q->creds = creds_copy(q->ring, credentials_current(), &error);
    return q->creds ? 0 : error;
}
/* The submitter's context: an io-wq worker of its process runs `q` (blocking class, IOSQE_ASYNC, or a request
 * that must run in another process's context). */
static void queue_async(struct iou_req* q) {
    struct iou_wq* w = wq_get(q->ring, q->pid);
    if (!w) { complete(q, -12, 0, true); return; }
    if (task_pid() != q->pid && !w->blockers && !w->poller) { complete(q, -125, 0, true); return; }   /* its process has no worker */
    int e = keep_creds(q); if (e) { complete(q, e, 0, true); return; }
    q->state = RQ_QUEUED; q->qnext = NULL;
    if (w->tail) w->tail->qnext = q; else w->head = q;
    w->tail = q;
    if (task_pid() == q->pid && !q->deferred && !w->idle && w->blockers < q->ring->wq_max[0] + q->ring->wq_max[1]) {
        if (spawn(w, false) < 0 && !w->blockers) { req_unlink_wq(q); complete(q, -11, 0, true); return; }
    }
    task_wake_channel(q->ring);
}
/* `q` waits for its file or its time, in its own process: the process's poller sees to it, however the program waits (an
 * eventfd, epoll, the mapped CQ). Linux needs no thread for that, so RLIMIT_NPROC does not refuse this one. Without one all
 * the same (no memory) the request fails instead of waiting for ever: false, and it is gone. */
static bool need_poller(struct iou_req* q) {
    struct iou_wq* w = wq_get(q->ring, task_pid());
    if (w && (w->poller || !spawn(w, true))) return true;
    complete(q, q->done ? (int32_t)q->done : -11, 0, true); return false;
}
/* Waiting requests of `pid`: the earliest timeout deadline (0: none), *any: polls or timeouts exist. */
static uint64_t next_deadline(struct iou_ring* r, uint32_t pid, bool* any) {
    uint64_t best = 0; *any = false;
    for (struct iou_req* q = r->reqs; q; q = q->next) {
        if (q->pid != pid || (q->state != RQ_POLL && q->state != RQ_TIMEOUT)) continue;
        *any = true;
        if (q->state == RQ_TIMEOUT && q->deadline && (!best || q->deadline < best)) best = q->deadline;
    }
    return best;
}

/* ---- execution ---- */
static bool stream(struct open_file* f) { return f && fd_pollable(f); }
/* Scratch user memory for a call's arguments, with its pages in: only the request is held here, so it may wait for memory. */
static int64_t scratch_map(uint64_t bytes) {
    uint64_t scratch = native_scratch_map(bytes); if ((int64_t)scratch < 0) return (int64_t)scratch;
    if (user_touch(scratch, bytes, true)) return (int64_t)scratch;
    native_scratch_unmap(scratch, bytes); return -12;
}
static int64_t recvmsg_staged(struct iou_req* q, uint64_t addr, uint32_t len);   /* abi3b */
static int64_t do_call(struct iou_req* q, bool nowait, uint64_t addr, uint32_t len) {
    struct sqe* s = &q->sqe; struct iou_ring* r = q->ring; bool pos = !stream(q->file) && s->off != ~0ULL;
    bool write = q->op == OP_WRITE || q->op == OP_WRITE_FIXED || q->op == OP_WRITEV;
    switch (q->op) {
    case OP_NOP: return s->op_flags & 1 ? (int64_t)(int32_t)s->len : 0;   /* IORING_NOP_INJECT_RESULT */
    case OP_READV: case OP_WRITEV:
        if (q->sel) return pos ? sys(17, FX, addr, len, s->off, 0, 0) : sys(0, FX, addr, len, 0, 0, 0);
        if (!pos) return s->op_flags ? sys(write ? 328 : 327, FX, s->addr, s->len, ~0ULL, 0, s->op_flags) : sys(write ? 20 : 19, FX, s->addr, s->len, 0, 0, 0);
        return sys(write ? 328 : 327, FX, s->addr, s->len, s->off, 0, s->op_flags);
    case OP_READ_FIXED: case OP_WRITE_FIXED: {
        if (s->buf_index >= r->nbufs) return -14;
        struct rbuf* b = &r->bufs[s->buf_index];
        if (!b->addr || addr < b->addr || addr + len < addr || addr + len > b->addr + b->len) return -14;
    }   /* fall through */
    case OP_READ: case OP_WRITE: case OP_READ_MULTISHOT: {
        int64_t res = pos ? sys(write ? 18 : 17, FX, addr, len, s->off, 0, 0) : sys(write ? 1 : 0, FX, addr, len, 0, 0, 0);
        if (write && res > 0 && (s->op_flags & 6) && !stream(q->file)) { int64_t e = sys(s->op_flags & 4 ? 74 : 75, FX, 0, 0, 0, 0, 0); if (e < 0) return e; }
        return res;
    }
    case OP_FSYNC: return sys(s->op_flags & 1 ? 75 : 74, FX, 0, 0, 0, 0, 0);
    case OP_SYNC_FILE_RANGE: return sys(277, FX, s->off, s->len, s->op_flags, 0, 0);
    case OP_SENDMSG: case OP_SENDMSG_ZC: return sys(46, FX, s->addr, s->op_flags & ~0x4000000ULL, 0, 0, 0);
    case OP_RECVMSG: return q->msg_saved ? recvmsg_staged(q, addr, len) : sys(47, FX, s->addr, s->op_flags, 0, 0, 0);   /* abi3b */
    case OP_ACCEPT: return install_direct(r, sys(288, FX, s->addr, s->off, s->op_flags, 0, 0), s->file_index);
    case OP_CONNECT: {
        int64_t res = sys(42, FX, s->addr, s->off, 0, 0, 0);
        if (q->phase && (res == -106 || res == 0)) return 0;          /* connected meanwhile (EISCONN) */
        if (res == -115 || res == -114) { q->phase = 1; return nowait ? -11 : res; }   /* EINPROGRESS: wait for POLLOUT */
        return res;
    }
    case OP_FALLOCATE: return sys(285, FX, s->len, s->off, s->addr, 0, 0);
    case OP_OPENAT: return install_direct(r, sys(257, (uint64_t)(int64_t)s->fd, s->addr, s->op_flags | 0x8000, s->len, 0, 0), s->file_index);
    case OP_OPENAT2: return install_direct(r, sys(437, (uint64_t)(int64_t)s->fd, s->addr, s->off, s->len, 0, 0), s->file_index);
    case OP_STATX: return sys(332, (uint64_t)(int64_t)s->fd, s->addr, s->op_flags, s->len, s->off, 0);
    case OP_FADVISE: return sys(221, FX, s->off, s->len, s->op_flags, 0, 0);
    case OP_MADVISE: return sys(28, s->addr, s->len, s->op_flags, 0, 0, 0);
    case OP_SEND: case OP_SEND_ZC:
        return sys(44, FX, addr, len, s->op_flags, s->off, s->off ? (uint16_t)s->file_index : 0);
    case OP_RECV: return sys(45, FX, addr, len, s->op_flags, 0, 0);
    case OP_EPOLL_CTL: return sys(233, (uint64_t)(int64_t)s->fd, s->len, (uint64_t)(int64_t)(int32_t)s->off, s->addr, 0, 0);
    case OP_SPLICE: case OP_TEE: {
        uint32_t flags = s->op_flags & ~0x80000000u;
        uint64_t in = q->file2 ? FX + 1 : (uint64_t)(int64_t)(int32_t)s->file_index;
        return q->op == OP_TEE ? kabi3_tee(in, FX, len, flags) : kabi3_splice(in, (int64_t)s->addr, FX, (int64_t)s->off, len, flags);
    }
    case OP_SHUTDOWN: return sys(48, FX, s->len, 0, 0, 0, 0);
    case OP_RENAMEAT: return sys(316, (uint64_t)(int64_t)s->fd, s->addr, (uint64_t)(int64_t)(int32_t)s->len, s->off, s->op_flags, 0);
    case OP_UNLINKAT: return sys(263, (uint64_t)(int64_t)s->fd, s->addr, s->op_flags, 0, 0, 0);
    case OP_MKDIRAT: return sys(258, (uint64_t)(int64_t)s->fd, s->addr, s->len, 0, 0, 0);
    case OP_SYMLINKAT: return sys(266, s->addr, (uint64_t)(int64_t)s->fd, s->off, 0, 0, 0);
    case OP_LINKAT: return sys(265, (uint64_t)(int64_t)s->fd, s->addr, (uint64_t)(int64_t)(int32_t)s->len, s->off, s->op_flags, 0);
    case OP_FSETXATTR: return sys(190, FX, s->addr, s->off, s->len, s->op_flags, 0);
    case OP_SETXATTR: return sys(188, s->addr3, s->addr, s->off, s->len, s->op_flags, 0);
    case OP_FGETXATTR: return sys(193, FX, s->addr, s->off, s->len, 0, 0);
    case OP_GETXATTR: return sys(191, s->addr3, s->addr, s->off, s->len, 0, 0);
    case OP_SOCKET: return install_direct(r, sys(41, (uint64_t)(int64_t)s->fd, s->off, s->len, 0, 0, 0), s->file_index);
    case OP_WAITID: return sys(247, s->len, (uint64_t)(int64_t)s->fd, s->off, s->file_index, 0, 0);
    case OP_FUTEX_WAIT: case OP_FUTEX_WAKE: {
        uint64_t op = (q->op == OP_FUTEX_WAIT ? 9 : 10) | ((uint32_t)s->fd & 128 ? 128 : 0);   /* *_BITSET | FUTEX_PRIVATE_FLAG */
        return sys(202, s->addr, op, s->off, 0, 0, s->addr3);
    }
    case OP_FUTEX_WAITV: return sys(449, s->addr, s->len, 0, 0, 0, 0);
    case OP_FTRUNCATE: return sys(77, FX, s->off, 0, 0, 0, 0);
    case OP_BIND: return sys(49, FX, s->addr, s->off, 0, 0, 0);
    case OP_LISTEN: return sys(50, FX, s->len, 0, 0, 0, 0);
    case OP_URING_CMD: {   /* sockets: SOCKET_URING_OP_SIOCINQ/SIOCOUTQ/GETSOCKOPT/SETSOCKOPT; other files EOPNOTSUPP */
        uint32_t cmd = (uint32_t)s->off, level = (uint32_t)s->addr, name = (uint32_t)(s->addr >> 32);
        if (cmd == 3) { int64_t res = sys(54, FX, level, name, s->addr3, s->file_index, 0); return res == -88 ? -95 : res; }
        if (cmd > 2) return -95;
        uint64_t scratch = (uint64_t)scratch_map(4096); if ((int64_t)scratch < 0) return (int64_t)scratch;
        int64_t res; uint32_t value = s->file_index;
        if (cmd == 2) {
            res = copy_to_user((void*)scratch, &value, 4) ? -14 : sys(55, FX, level, name, s->addr3, scratch, 0);
            if (!res) res = copy_from_user(&value, (const void*)scratch, 4) ? -14 : (int64_t)value;
        } else {
            res = sys(16, FX, cmd ? 0x5411 : 0x541B, scratch, 0, 0, 0);   /* TIOCOUTQ / FIONREAD */
            if (!res) res = copy_from_user(&value, (const void*)scratch, 4) ? -14 : (int64_t)value;
        }
        native_scratch_unmap(scratch, 4096);
        return res == -88 || res == -25 ? -95 : res;
    }
    }
    return -22;
}
/* abi3b: recvmsg through the msghdr saved at submission, staged in scratch user memory: the provided buffer as its one
 * iovec (IOSQE_BUFFER_SELECT), or the iovecs past what MSG_WAITALL already received; msg_namelen, msg_controllen and
 * msg_flags then go back to the caller's msghdr, as Linux's __sys_recvmsg_sock writes them. */
static int64_t recvmsg_staged(struct iou_req* q, uint64_t addr, uint32_t len) {
    if (!q->sel && !q->done) {   /* the caller's msghdr is still what it was at submission: use it directly (no staging) */
        uint64_t now[7]; if (!copy_from_user(now, (const void*)q->sqe.addr, 56) && !memcmp(now, q->msg, 56)) return sys(47, FX, q->sqe.addr, q->sqe.op_flags, 0, 0, 0);
    }
    uint64_t count = q->sel ? 1 : q->msg[3], bytes = (64 + count * 16 + 4095) & ~4095ULL;
    uint64_t scratch = (uint64_t)scratch_map(bytes); if ((int64_t)scratch < 0) return (int64_t)scratch;
    uint64_t m[7]; memcpy(m, q->msg, sizeof(m)); m[2] = scratch + 64; int64_t res = 0;
    if (q->sel) { uint64_t v[2] = {addr, len}; m[3] = 1; if (copy_to_user((void*)m[2], v, 16)) res = -14; }
    else {
        uint64_t skip = q->done, n = 0;
        for (uint64_t i = 0; i < count && !res; i++) {
            uint64_t v[2]; if (copy_from_user(v, (const void*)(q->msg[2] + i * 16), 16)) { res = -14; break; }
            if (skip >= v[1]) { skip -= v[1]; continue; }
            v[0] += skip; v[1] -= skip; skip = 0;
            if (copy_to_user((void*)(m[2] + n++ * 16), v, 16)) res = -14;
        }
        m[3] = n;
        if (q->done) { m[0] = 0; m[1] = 0; m[4] = 0; m[5] = 0; }   /* a MSG_WAITALL continuation: only more data */
    }
    if (!res) res = copy_to_user((void*)scratch, m, 56) ? -14 : sys(47, FX, scratch, q->sqe.op_flags, 0, 0, 0);
    if (res >= 0 && !q->done) {
        uint64_t out[7];
        if (!copy_from_user(out, (const void*)scratch, 56)) {   /* (best effort: the caller's msghdr may be gone, as Linux's put_user) */
            uint32_t namelen = (uint32_t)out[1], flags = (uint32_t)out[6];
            user_touch(q->sqe.addr, 56, true);   /* (it may have been swapped out during the call) */
            copy_to_user((void*)(q->sqe.addr + 8), &namelen, 4); copy_to_user((void*)(q->sqe.addr + 40), &out[5], 8); copy_to_user((void*)(q->sqe.addr + 48), &flags, 4);
        }
    }
    native_scratch_unmap(scratch, bytes); return res;
}
/* Run the request's call once: nowait = O_NONBLOCK for a pollable file (a -EAGAIN then arms a poll). */
static int64_t attempt(struct iou_req* q, bool nowait) {
    uint64_t addr = q->sqe.addr; uint32_t len = q->sqe.len;
    if ((q->sflags & SQE_BUFFER_SELECT) && (op_info[q->op] & F_BUFSEL)) {
        if (q->op == OP_READV) {   /* one iovec: its length caps the buffer */
            uint64_t v[2]; if (q->sqe.len != 1 || copy_from_user(v, (const void*)q->sqe.addr, 16)) return q->sqe.len != 1 ? -22 : -14;
            len = (uint32_t)(v[1] > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : v[1]);
        }
        if (q->op == OP_RECVMSG) len = q->msg_cap;   /* abi3b */
        if (q->sel) { if (!len || len > q->blen) len = q->blen; addr = q->baddr; }   /* MSG_WAITALL goes on in the buffer it has */
        else { int e = buf_select(q, &addr, &len); if (e) return e; }
    }
    if ((q->op == OP_RECV || q->op == OP_SEND) && q->done) { addr += q->done; len -= (uint32_t)q->done; }
    bool toggle = nowait && stream(q->file); uint64_t saved = 0;
    if (toggle) saved = fd_flags_exchange(q->file, fd_status_flags(q->file) | 0x800);
    struct open_file **files = task_fixed_files(), *before[2] = {files[0], files[1]};
    files[0] = q->file; files[1] = q->file2;
    struct credentials *own = q->creds, *caller = NULL;   /* lent to this thread for the call: no copy that could fail */
    if (own) { q->creds = NULL; caller = task_credentials_exchange(own); }
    int64_t res = do_call(q, nowait, addr, len);
    if (own) q->creds = task_credentials_exchange(caller);
    files[0] = before[0]; files[1] = before[1];
    if (toggle) fd_flags_exchange(q->file, (fd_status_flags(q->file) & ~0x800ULL) | (saved & 0x800));
    if (q->sel && res < 0 && !q->done) buf_recycle(q);
    return res;
}
static int64_t run(struct iou_req* q, bool nowait) {
    int64_t res; do res = attempt(q, nowait); while (page_waited(res));   /* (its own look at an iovec or a buffer ring) */
    return res;
}
/* Linux: a read/write that moved fewer bytes than asked fails its link (REQ_F_FAIL). */
static bool short_transfer(struct iou_req* q, int64_t res) {
    if (!(op_info[q->op] & F_RW) || res < 0 || q->sel) return false;
    uint64_t want = q->sqe.len;
    if (q->op == OP_READV || q->op == OP_WRITEV) {
        want = 0;
        for (uint32_t i = 0; i < q->sqe.len && i < 1024; i++) { uint64_t size = 0; copy_from_user(&size, (const void*)(q->sqe.addr + i * 16ULL + 8), 8); want += size; }
    }
    return (uint64_t)res < want;
}
/* abi3b: MSG_WAITALL gathers only on SOCK_STREAM / SOCK_SEQPACKET (Linux io_net_retry; a datagram is one message:
 * liburing recv-msgall), and recvmsg gathers too (recv-msgall-stream): its total from the saved msghdr (prep_check). */
static bool waitall(const struct iou_req* q) {
    if (!(q->sqe.op_flags & 0x100) || !(q->op == OP_RECV || q->op == OP_SEND || (q->op == OP_RECVMSG && !(q->sflags & SQE_BUFFER_SELECT)))) return false;
    int type = fd_socket_type(q->file); return type == 1 || type == 5;
}
static uint64_t wa_len(const struct iou_req* q) {   /* what it waits for: the whole selected buffer when that is smaller, or no length was given */
    return q->op == OP_RECVMSG ? q->wa_total : q->sel && (!q->sqe.len || q->blen < q->sqe.len) ? q->blen : q->sqe.len;
}
/* The outcome of one attempt: complete, post a multishot CQE and continue, or wait (poll). Returns true while the
 * request still exists. */
static bool settle(struct iou_req* q, int64_t res, bool nowait) {
    bool over = q->cancelled || q->ring->dead;   /* cancelled while it ran (cancel_one, timeout_fire, a closed ring): it does not wait again */
    if (over && (res == -11 || res == -4)) res = -125;
    uint32_t direction = op_info[q->op] & F_IN ? 1 : 4;
    bool nonblock_file = q->file && (fd_status_flags(q->file) & 0x800) && !fd_nowait_capable(q->file);
    bool msg_op = q->op == OP_RECV || q->op == OP_SEND || q->op == OP_RECVMSG || q->op == OP_SENDMSG || q->op == OP_SEND_ZC || q->op == OP_SENDMSG_ZC;
    bool final = ((op_info[q->op] & F_RW) && (nonblock_file || (q->sqe.op_flags & 8))) || (msg_op && (q->sqe.op_flags & 0x40));
    if (res == -11 && nowait && stream(q->file) && !final) {   /* O_NONBLOCK (no FMODE_NOWAIT) / RWF_NOWAIT / MSG_DONTWAIT: -EAGAIN */
        if (q->op == OP_ACCEPT && (q->sqe.ioprio & 2) && !q->multishot) { complete(q, -11, 0, true); return false; }   /* IORING_ACCEPT_DONTWAIT */
        if (!(res = keep_creds(q))) {
            poll_arm(q, q->op == OP_CONNECT ? 4 : direction);
            return task_pid() != q->pid || need_poller(q);
        }
    }
    if (q->multishot && res >= 0 && !(res == 0 && (q->op == OP_RECV || q->op == OP_READ_MULTISHOT)) && !over && !keep_creds(q)) {
        if (!mshot_post(q, (int32_t)res, 0)) return false;
        poll_hook_arm(q, direction); kick(q);   /* retry at once, until -EAGAIN */
        return task_pid() != q->pid || need_poller(q);
    }
    if (waitall(q) && res > 0 && q->done + (uint64_t)res < wa_len(q) && !q->multishot && !over && !keep_creds(q)) {
        q->done += (uint64_t)res; poll_arm(q, direction); return task_pid() != q->pid || need_poller(q);
    }
    if (waitall(q) && res >= 0) res += (int64_t)q->done;
    else if (waitall(q) && q->done) res = (int64_t)q->done;
    bool failed = short_transfer(q, res) || (waitall(q) && (uint64_t)res < wa_len(q));
    if (q->op == OP_SEND_ZC || q->op == OP_SENDMSG_ZC) {   /* copied, so the buffer is free at once: the notification follows */
        struct iou_ring* r = q->ring; uint64_t ud = q->sqe.user_data;
        complete(q, (int32_t)res, CQE_F_MORE, failed); post(r, ud, 0, CQE_F_NOTIF, false); return false;
    }
    complete(q, (int32_t)(res < -4095 ? -22 : res), 0, failed); return false;
}
static int64_t cancel_call(struct iou_ring* r, const struct sqe* s, uint32_t flags, uint64_t user_data, struct iou_req* self);
static int64_t msg_ring(struct iou_req* q, const struct sqe* s, struct open_file* target);
static int64_t poll_remove(struct iou_ring* r, const struct sqe* s);
static int64_t timeout_remove(struct iou_ring* r, const struct sqe* s);
/* Ops that never call a system call (the ring itself). Returns 1 when handled. */
static int inline_op(struct iou_req* q, int64_t* res) {
    struct iou_ring* r = q->ring; struct sqe* s = &q->sqe;
    switch (q->op) {
    case OP_ASYNC_CANCEL: *res = cancel_call(r, s, s->op_flags, s->addr, q); return 1;
    case OP_POLL_REMOVE: *res = poll_remove(r, s); return 1;
    case OP_TIMEOUT_REMOVE: *res = timeout_remove(r, s); return 1;
    case OP_PROVIDE_BUFFERS: case OP_REMOVE_BUFFERS: *res = provide_buffers(r, s, q->op == OP_REMOVE_BUFFERS); return 1;
    case OP_FILES_UPDATE: *res = files_update(r, (uint32_t)s->off, s->addr, 0, s->len); return 1;
    case OP_MSG_RING: *res = msg_ring(q, s, q->file); return 1;
    case OP_CLOSE:
        if (s->file_index) {
            uint32_t slot = s->file_index - 1;
            *res = !r->files ? -6 : slot >= r->nfiles ? -22 : !r->files[slot] ? -9 : (file_slot_set(r, slot, NULL, 0), 0); return 1;
        } else {
            struct open_file* f = fd_peek((uint64_t)(int64_t)s->fd);
            *res = !f || is_ring(f) ? -9 : sys(3, (uint64_t)(int64_t)s->fd, 0, 0, 0, 0, 0); return 1;
        }
    case OP_FIXED_FD_INSTALL: {
        int fd = fd_install(q->file, 0, !(s->op_flags & 1)); *res = fd; return 1;
    }
    }
    return 0;
}
/* abi3b: FUTEX_WAIT / FUTEX_WAITV are armed at issue (Linux io_futex_wait): the words checked and the waiter queued
 * under one sched_lock (process.c task_futex_async_arm), so a FUTEX_WAKE submitted right after finds it (liburing
 * futex.t test_order; they ran on io-wq workers and could queue after the wake). FUTEX_WAKE marks it fired and wakes
 * the ring; pump completes it (0, or the index of the woken word). A mismatch: -EAGAIN at once. */
static void futex_arm(struct iou_req* q) {
    struct sqe* s = &q->sqe; unsigned count = q->op == OP_FUTEX_WAIT ? 1 : s->len; int e;
    uint64_t bytes = count * (sizeof(uint64_t) + sizeof(uint32_t) + sizeof(bool));
    uint64_t* address = kalloc(bytes); if (!address) { complete(q, -12, 0, true); return; }
    uint32_t* value = (uint32_t*)(address + count); bool* private_word = (bool*)(value + count);
    q->fx_count = count;
    do {
        e = 0;
        if (q->op == OP_FUTEX_WAIT) { address[0] = s->addr; value[0] = (uint32_t)s->off; private_word[0] = ((uint32_t)s->fd & 128) != 0; }
        else for (unsigned i = 0; i < count && !e; i++) {
            struct { uint64_t val, uaddr; uint32_t flags, reserved; } w;
            if (copy_from_user(&w, (const void*)(s->addr + i * 24ULL), 24)) e = -14;
            else { address[i] = w.uaddr; value[i] = (uint32_t)w.val; private_word[i] = (w.flags & 128) != 0; }
        }
        if (!e) e = task_futex_async_arm(count, address, value, private_word, q->op == OP_FUTEX_WAIT ? (uint32_t)s->addr3 : 0xFFFFFFFFU,
                                         q->ring, &q->ring->fx_counter, &q->fx_fired, &q->fx_handle);
    } while (page_waited(e));
    kfree(address, bytes);
    if (!e && (q->cancelled || q->ring->dead)) {   /* cancelled while it waited for a page: it does not wait again */
        e = !futex_fired(q) ? -125 : q->op == OP_FUTEX_WAIT ? 0 : q->fx_fired; complete(q, e, 0, e < 0); return;
    }
    if (e) { complete(q, e, 0, true); return; }
    q->state = RQ_POLL; need_poller(q);
}
/* abi3b: IORING_OP_WAITID armed, as Linux io_waitid (a wait-queue entry, no io-wq worker): tried with WNOHANG at issue
 * and by every pump of the submitting process (a child's exit wakes all its tasks: the poller, an io_uring_enter); a
 * cancel or link timeout then ends it at once with -ECANCELED (on a worker, the interrupted waitid only gave up once the
 * child was reaped elsewhere: liburing waitid.t test_noexit). Without an infop (nothing tells a found child from none)
 * it still blocks a worker. true: completed. */
static bool waitid_try(struct iou_req* q) {
    struct sqe* s = &q->sqe; int64_t res; uint32_t found = 0;
    struct credentials *own = q->creds, *caller = NULL;   /* lent to this thread, as in attempt() */
    if (own) { q->creds = NULL; caller = task_credentials_exchange(own); }
    do {
        uint32_t zero = 0;
        res = copy_to_user((void*)(s->off + 16), &zero, 4) ? -14 :   /* si_pid */
              sys(247, s->len, (uint64_t)(int64_t)s->fd, s->off, s->file_index | 1 /* WNOHANG */, 0, 0);
        if (res >= 0 && copy_from_user(&found, (const void*)(s->off + 16), 4)) res = -14;
    } while (page_waited(res));
    if (own) q->creds = task_credentials_exchange(caller);
    if (res >= 0 && !found && !(s->file_index & 1)) {
        if (!q->cancelled && !q->ring->dead) return false;
        res = -125;
    }
    complete(q, (int32_t)res, 0, res < 0); return true;
}
static void waitid_retries(struct iou_ring* r) {
    uint32_t pid = task_pid(); if (!r->child_waits) return;
    for (struct iou_req* q = walk_first(r); q; q = walk_next(q))
        if (q->child_wait && q->state == RQ_POLL && q->pid == pid) { q->state = RQ_ISSUING; if (!waitid_try(q)) q->state = RQ_POLL; }
}
static void futex_completions(struct iou_ring* r) {   /* pump: the futex waits FUTEX_WAKE fired */
    unsigned seen = __atomic_load_n(&r->fx_counter, __ATOMIC_ACQUIRE);
    if (seen == r->fx_seen) return;
    r->fx_seen = seen;
    for (struct iou_req* q = walk_first(r); q; q = walk_next(q))
        if (q->state == RQ_POLL && futex_fired(q)) complete(q, q->op == OP_FUTEX_WAIT ? 0 : q->fx_fired, 0, false);
}
/* A thread of the ring sleeps until something happens there. FUTEX_WAKE takes no big lock: what it fired since the last
 * look (futex_completions) is seen as the sleep begins. */
static int ring_wait(struct iou_ring* r, uint64_t deadline) { return task_wait_word(r, deadline, &r->fx_counter, r->fx_seen); }
/* Run a request in its submitter's process: ring-only ops, polls and timeouts, else the call (inline, or an io-wq
 * worker for the blocking class / IOSQE_ASYNC). */
static void execute(struct iou_req* q) {
    int64_t res = 0; struct iou_ring* r = q->ring;
    int handled; do handled = inline_op(q, &res); while (handled && page_waited(res));
    if (handled) { complete(q, (int32_t)res, 0, res < 0); return; }
    if (q->op == OP_POLL_ADD) {
        uint32_t ready = fd_ready(q->file) & poll_mask(q);
        if (ready && !q->multishot) { complete(q, (int32_t)ready, 0, false); return; }
        if (ready && (r->setup & SETUP_DEFER_TASKRUN)) {   /* abi3b: Linux runs a multishot poll found ready at arm as task
            work (__io_poll_execute): a DEFER_TASKRUN ring sees its CQE at the next GETEVENTS (liburing poll.t test_missing_events) */
            uint32_t saved = r->enter_tid; r->enter_tid = 0; bool alive = mshot_post(q, (int32_t)ready, 0); r->enter_tid = saved;
            if (!alive) return;
        } else if (ready && !mshot_post(q, (int32_t)ready, 0)) return;
        poll_hook_arm(q, q->events); if (!ready && (fd_ready(q->file) & poll_mask(q))) kick(q);
        need_poller(q); return;
    }
    if (q->op == OP_TIMEOUT) {
        q->deadline = deadline_for(q->interval, q->tflags);
        if (q->sqe.off && !q->multishot) q->target = r->cq_events + (uint32_t)q->sqe.off;
        q->state = RQ_TIMEOUT; if (q->target) r->timeouts_by_count++;
        timeout_armed(r, q->deadline);
        need_poller(q); return;
    }
    if (q->op == OP_LINK_TIMEOUT) { complete(q, -22, 0, true); return; }   /* (not after a linked request) */
    if (q->op == OP_FUTEX_WAIT || q->op == OP_FUTEX_WAITV) { futex_arm(q); return; }   /* abi3b: queued now, as Linux io_futex_wait */
    if (q->op == OP_WAITID && q->sqe.off) {   /* abi3b: armed, not on a worker */
        int e = keep_creds(q); if (e) { complete(q, e, 0, true); return; }   /* (first: it may sleep, and a child end meanwhile) */
        q->state = RQ_ISSUING; if (waitid_try(q)) return;
        q->child_wait = true; r->child_waits++; q->state = RQ_POLL; need_poller(q); return;
    }
    if ((q->sflags & SQE_ASYNC) || (op_info[q->op] & F_BLOCK)) { queue_async(q); return; }
    bool poll_first = (op_info[q->op] & (F_IN | F_OUT)) && stream(q->file) &&
                      (q->op == OP_RECV || q->op == OP_SEND || q->op == OP_RECVMSG || q->op == OP_SENDMSG || q->op == OP_ACCEPT) &&
                      (q->sqe.ioprio & (q->op == OP_ACCEPT ? 4 : 1));   /* IORING_RECVSEND_POLL_FIRST / IORING_ACCEPT_POLL_FIRST */
    if (poll_first) {
        int e = keep_creds(q); if (e) { complete(q, e, 0, true); return; }
        poll_arm(q, op_info[q->op] & F_IN ? 1 : 4); need_poller(q); return;
    }
    if ((r->setup & SETUP_IOPOLL) && (op_info[q->op] & F_RW)) { complete(q, -95, 0, true); return; }
    q->state = RQ_ISSUING;
    res = run(q, true);
    if (settle(q, res, true) && q->multishot && q->state == RQ_POLL && res >= 0) kick(q);   /* until -EAGAIN */
}
/* Submission-time validation (Linux io_*_prep): an error fails the SQE at once. */
static int prep_check(struct iou_req* q) {
    struct iou_ring* r = q->ring; struct sqe* s = &q->sqe;
    if (q->op >= OP_LAST || (q->sflags & ~127u)) return -22;
    uint8_t info = op_info[q->op];
    if (!(info & F_OK)) return -95;
    if (r->restricted && (!(r->op_allowed >> q->op & 1) || (q->sflags & ~r->flags_allowed) || (q->sflags & r->flags_required) != r->flags_required)) return -13;
    if ((q->sflags & SQE_BUFFER_SELECT) && !(info & F_BUFSEL)) return -22;
    if ((q->sflags & SQE_FIXED_FILE) && !(info & F_FILE)) return -22;
    if ((r->setup & SETUP_IOPOLL) && !(info & F_RW) && q->op != OP_NOP && q->op != OP_PROVIDE_BUFFERS && q->op != OP_REMOVE_BUFFERS &&
        q->op != OP_FILES_UPDATE && q->op != OP_MSG_RING && q->op != OP_URING_CMD) return -22;
    if (s->ioprio && !(info & F_RW) && q->op != OP_READ_MULTISHOT && q->op != OP_RECV && q->op != OP_SEND && q->op != OP_RECVMSG &&
        q->op != OP_SENDMSG && q->op != OP_SEND_ZC && q->op != OP_SENDMSG_ZC && q->op != OP_ACCEPT && q->op != OP_URING_CMD) return -22;
    if ((info & F_RW) && s->ioprio) {   /* ioprio_check_cap */
        uint32_t class = s->ioprio >> 13;
        if (class > 3 || (class == 0 && (s->ioprio & 0x1FFF))) return -22;
        if (class == 1 && !credentials_capable(credentials_current(), NULL, 21) && !credentials_capable(credentials_current(), NULL, 23)) return -1;
    }
    if (s->personality && (s->personality > r->npers || !r->pers[s->personality - 1])) return -22;
    switch (q->op) {
    case OP_NOP: if (s->op_flags & ~1u) return -22; break;
    case OP_READ: case OP_WRITE: case OP_READV: case OP_WRITEV: case OP_READ_FIXED: case OP_WRITE_FIXED:
        if (s->op_flags & ~0x1Fu) return -95;   /* RWF_HIPRI DSYNC SYNC NOWAIT APPEND */
        if ((int64_t)s->off < -1) return -22;
        if (q->op == OP_READV && (q->sflags & SQE_BUFFER_SELECT) && s->len != 1) return -22;
        break;
    case OP_READ_MULTISHOT:
        if (!(q->sflags & SQE_BUFFER_SELECT) || (s->off != 0 && s->off != ~0ULL) || s->op_flags) return -22;
        q->multishot = true; break;
    case OP_FSYNC: if ((s->op_flags & ~1u) || s->addr || s->buf_index || s->file_index) return -22; break;
    case OP_POLL_ADD:
        if (s->addr || s->buf_index || s->off || s->file_index || (s->len & ~9u)) return -22;
        q->events = s->op_flags & 0xFFFF; q->multishot = (s->len & 1) != 0;
        if (q->multishot && (q->sflags & SQE_CQE_SKIP_SUCCESS)) return -22;
        break;
    case OP_RECV: case OP_SEND: case OP_RECVMSG: case OP_SENDMSG:
        if (s->ioprio & ~(q->op == OP_RECV || q->op == OP_RECVMSG ? 3u : 1u)) return -22;
        if (s->ioprio & 2) {   /* IORING_RECV_MULTISHOT */
            if (!(q->sflags & SQE_BUFFER_SELECT) || q->op != OP_RECV || (s->op_flags & 0x100)) return -22;
            q->multishot = true;
        }
        if (q->op == OP_RECVMSG) {   /* abi3b: the msghdr is read now (Linux io_recvmsg_prep copies it: the caller's may be gone) */
            if (copy_from_user(q->msg, (const void*)s->addr, 56)) return -14;
            q->msg_saved = true; q->wa_total = 0;
            if (q->sflags & SQE_BUFFER_SELECT) {   /* one iovec at most: its length caps the provided buffer (liburing send_recvmsg) */
                if (q->msg[3] > 1) return -22;
                if (q->msg[3] == 1) { uint64_t v[2]; if (copy_from_user(v, (const void*)q->msg[2], 16)) return -14; q->msg_cap = (uint32_t)(v[1] > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : v[1]); }
            } else if (q->msg[3] > 1024) return -90;   /* UIO_MAXIOV: EMSGSIZE */
            else if (s->op_flags & 0x100) for (uint64_t i = 0; i < q->msg[3]; i++) {   /* MSG_WAITALL: the total (wa_len) */
                uint64_t v[2]; if (copy_from_user(v, (const void*)(q->msg[2] + i * 16), 16)) return -14;
                q->wa_total = q->wa_total + v[1] < v[1] ? ~0ULL : q->wa_total + v[1];
            }
        }
        break;
    case OP_SEND_ZC: case OP_SENDMSG_ZC: if (s->ioprio & ~1u) return -22; break;
    case OP_ACCEPT:
        if (s->len || s->buf_index || (s->ioprio & ~7u)) return -22;
        if (s->file_index && (s->op_flags & 0x80000)) return -22;
        if (s->ioprio & 1) { if (s->file_index && s->file_index != FILE_INDEX_ALLOC) return -22; q->multishot = true; }
        break;
    case OP_OPENAT: case OP_OPENAT2: case OP_SOCKET:
        if (s->buf_index) return -22;
        if (q->op == OP_OPENAT && s->file_index && (s->op_flags & 0x80000)) return -22;
        if (q->op == OP_SOCKET && (s->op_flags || (s->file_index && (s->off & 0x80000)))) return -22;
        break;
    case OP_CLOSE:
        if (s->off || s->addr || s->len || s->op_flags || s->buf_index) return -22;
        if (q->sflags & SQE_FIXED_FILE) return -9;
        if (s->file_index && s->fd) return -22;
        break;
    case OP_TIMEOUT: case OP_LINK_TIMEOUT:
        q->tflags = s->op_flags;
        if (s->buf_index || s->len != 1 || s->file_index) return -22;
        if (q->tflags & ~(T_ABS | T_BOOTTIME | T_REALTIME | T_ETIME_SUCCESS | T_MULTISHOT)) return -22;
        if ((q->tflags & T_BOOTTIME) && (q->tflags & T_REALTIME)) return -22;
        if (q->op == OP_LINK_TIMEOUT && (s->off || (q->tflags & T_MULTISHOT))) return -22;
        if ((q->tflags & T_MULTISHOT) && (q->tflags & T_ABS)) return -22;
        q->multishot = (q->tflags & T_MULTISHOT) != 0; q->repeats = (uint32_t)s->off;
        return timespec_ns(s->addr, &q->interval);
    case OP_TIMEOUT_REMOVE:
        if (s->buf_index || s->len || s->file_index || (s->op_flags & ~(T_UPDATE | T_LINK_UPDATE | T_ABS | T_BOOTTIME | T_REALTIME))) return -22;
        if (!(s->op_flags & (T_UPDATE | T_LINK_UPDATE)) && s->op_flags) return -22;
        break;
    case OP_ASYNC_CANCEL:
        if (s->off || s->file_index || (s->op_flags & ~0x3Fu)) return -22;
        if ((s->op_flags & CANCEL_ANY) && (s->op_flags & (CANCEL_FD | CANCEL_OP))) return -22;
        break;
    case OP_SPLICE: case OP_TEE:
        if (s->op_flags & ~0x8000000Fu) return -22;
        if (q->op == OP_TEE && (s->addr || s->off)) return -22;
        break;
    case OP_MSG_RING: if (s->buf_index || s->personality) return -22; break;
    case OP_FUTEX_WAIT: case OP_FUTEX_WAKE:
        if (s->len || s->op_flags || s->buf_index || s->file_index) return -22;
        if (((uint32_t)s->fd & ~(3u | 128u)) || ((uint32_t)s->fd & 3) != 2) return -22;   /* FUTEX2_SIZE_U32 (+ FUTEX2_PRIVATE) */
        if ((s->off >> 32) || (s->addr3 >> 32) || (s->addr & 3)) return -22;
        if (q->op == OP_FUTEX_WAIT && !(uint32_t)s->addr3) return -22;
        break;
    case OP_FUTEX_WAITV: {   /* io_futexv_prep: no flags or mask; the vector is parsed now */
        if (s->fd || s->buf_index || s->file_index || s->off || s->op_flags || s->addr3 || !s->len || s->len > 128) return -22;
        for (uint32_t i = 0; i < s->len; i++) {
            struct { uint64_t val, uaddr; uint32_t flags, reserved; } w;
            if (copy_from_user(&w, (const void*)(s->addr + i * 24ULL), 24)) return -14;
            if ((w.flags & ~(3u | 128u)) || (w.flags & 3) != 2 || w.reserved || (w.val >> 32) || (w.uaddr & 3)) return -22;
        }
        break;
    }
    case OP_FIXED_FD_INSTALL: if (!(q->sflags & SQE_FIXED_FILE)) return -9; if ((s->op_flags & ~1u) || s->off || s->addr || s->len || s->file_index) return -22;
        if (s->personality) return -1; break;   /* REQ_F_CREDS: EPERM */
    case OP_BIND: if (s->len || s->buf_index || s->op_flags || s->file_index) return -22; break;
    case OP_LISTEN: if (s->addr || s->buf_index || s->op_flags || s->file_index || s->off) return -22; break;
    case OP_FTRUNCATE: if (s->addr || s->len || s->op_flags || s->buf_index || s->file_index) return -22; break;
    case OP_SHUTDOWN: if (s->off || s->addr || s->op_flags || s->buf_index || s->file_index) return -22; break;
    case OP_EPOLL_CTL: if (s->buf_index || s->file_index) return -22; break;
    }
    return 0;
}
/* Issue-time resolution (IORING_FEAT_LINKED_FILE): the files. */
static int prep_files(struct iou_req* q) {
    struct iou_ring* r = q->ring; struct sqe* s = &q->sqe;
    if (op_info[q->op] & F_FILE) {
        struct open_file* f;
        if (q->sflags & SQE_FIXED_FILE) {
            if (!r->files || (uint32_t)s->fd >= r->nfiles || !(f = r->files[(uint32_t)s->fd])) return -9;
        } else if (q->op == OP_FIXED_FD_INSTALL || !(f = fd_peek((uint64_t)(int64_t)s->fd))) return -9;   /* (pinned below; a closed descriptor's file goes with the request, not with io_uring_enter) */
        fd_pin(f); q->file = f;
    }
    if ((q->op == OP_SPLICE || q->op == OP_TEE) && (s->op_flags & 0x80000000u)) {   /* SPLICE_F_FD_IN_FIXED */
        struct open_file* f; if (!r->files || s->file_index >= r->nfiles || !(f = r->files[s->file_index])) return -9;
        fd_pin(f); q->file2 = f;
    }
    if (q->op == OP_MSG_RING && !is_ring(q->file)) return -77;
    if (q->op == OP_READ_MULTISHOT && !stream(q->file)) return -77;   /* EBADFD: needs a pollable file */
    return 0;
}
static void issue(struct iou_req* q) {
    struct iou_ring* r = q->ring; struct iou_req* lt = NULL;
    if (r->dead || q->cancelled) { cancel_chain(q); return; }   /* (its process exited while it was on the ready list) */
    if (q->link && q->link->op == OP_LINK_TIMEOUT) {   /* pair it with its linked timeout */
        lt = q->link; q->link = lt->link; lt->link = NULL;
        lt->deadline = deadline_for(lt->interval, lt->tflags);
        lt->state = RQ_TIMEOUT; lt->lt_target = q; q->lt = lt; lt->issued = true; r->inflight++; timeout_armed(r, lt->deadline);
    }
    if (!q->issued) { q->issued = true; r->inflight++; }
    if (task_pid() != q->pid) { q->deferred = true; queue_async(q); return; }   /* another process's context: its own workers */
    q->state = RQ_ISSUING;   /* a linked timeout that fires meanwhile leaves it to this thread */
    if (lt) need_poller(lt);
    int e = prep_files(q); if (e) { complete(q, e, 0, true); return; }
    execute(q);
}
/* IOSQE_IO_DRAIN: start only when everything submitted before has completed; later requests queue behind it. */
static struct iou_req* defer_pop(struct iou_ring* r);
static void drain_check(struct iou_ring* r) {
    while (r->defer) {
        struct iou_req* q = r->defer;
        if ((q->sflags & SQE_IO_DRAIN) && r->inflight) return;
        issue_later(defer_pop(r));
    }
}
static void queue_chain(struct iou_req* q) {
    struct iou_ring* r = q->ring;
    if (!r->dead && (r->defer || ((q->sflags & SQE_IO_DRAIN) && r->inflight))) {
        int e = keep_creds(q); if (e) { complete(q, e, 0, true); return; }
        q->state = RQ_DEFER; q->qnext = NULL;
        if (r->defer_tail) r->defer_tail->qnext = q; else r->defer = q;
        r->defer_tail = q; return;
    }
    issue(q);
}

/* ---- cancellation ---- */
static bool cancel_one(struct iou_req* q) {   /* true: cancelled now; false: running (interrupted) */
    if (q->finished) { poll_disarm(q); q->sflags |= SQE_CQE_SKIP_SUCCESS; complete(q, 0, 0, false); return true; }   /* its last CQE is out */
    if (q->state == RQ_RUNNING) { q->cancelled = true; if (q->worker) task_io_worker_zap(q->worker); return false; }
    poll_disarm(q); req_unlink_wq(q);
    if (q->state == RQ_DEFER) {
        struct iou_ring* r = q->ring;
        for (struct iou_req** link = &r->defer; *link; link = &(*link)->qnext) if (*link == q) { *link = q->qnext; break; }
        r->defer_tail = NULL; for (struct iou_req* p = r->defer; p; p = p->qnext) r->defer_tail = p;
    }
    complete(q, -125, 0, true); return true;
}
/* IORING_ASYNC_CANCEL_FD: the file is looked up once and kept, because cancelling may sleep. */
static int cancel_file(struct iou_ring* r, const struct sqe* s, uint32_t flags, struct open_file** file) {
    *file = NULL; if (!(flags & CANCEL_FD)) return 0;
    if (!(flags & CANCEL_FD_FIXED)) *file = fd_peek((uint64_t)(int64_t)s->fd);
    else if (r->files && (uint32_t)s->fd < r->nfiles) *file = r->files[(uint32_t)s->fd];
    if (!*file) return -9;
    fd_pin(*file); return 0;
}
static bool cancel_match(const struct sqe* s, uint32_t flags, uint64_t user_data, const struct open_file* file, const struct iou_req* q) {
    if (flags & CANCEL_ANY) return true;
    if ((flags & CANCEL_FD) && q->file != file) return false;
    if ((flags & CANCEL_OP) && q->op != s->len) return false;
    if ((!(flags & (CANCEL_FD | CANCEL_OP | CANCEL_ANY)) || (flags & CANCEL_USERDATA)) && q->sqe.user_data != user_data) return false;
    return true;
}
static int64_t cancel_matching(struct iou_ring* r, const struct sqe* s, uint32_t flags, uint64_t user_data, const struct open_file* file, struct iou_req* self) {
    int64_t found = 0; bool running = false;
    for (struct iou_req* q = walk_first(r); q; q = walk_next(q)) {
        if (q == self || !at_rest(q) || futex_fired(q) || (q->cancelled && q->state == RQ_RUNNING) || !cancel_match(s, flags, user_data, file, q)) continue;
        /* abi3b: Linux io_try_cancel returns what the waitid / futex cancel paths count (1) - a waitid that runs here on an
         * io-wq worker is interrupted, which Linux's (armed, not running) one never is (liburing futex.t, waitid.t) */
        bool counted = q->op == OP_WAITID || q->op == OP_FUTEX_WAIT || q->op == OP_FUTEX_WAITV;
        if (cancel_one(q) || counted) found++; else running = true;
        if (!(flags & CANCEL_ALL)) { walk_end(q); return running ? -114 : counted; }   /* the first one */
    }
    if (flags & (CANCEL_ALL | CANCEL_ANY)) return found ? found : running ? -114 : -2;
    return running ? -114 : -2;
}
static int64_t cancel_call(struct iou_ring* r, const struct sqe* s, uint32_t flags, uint64_t user_data, struct iou_req* self) {
    struct open_file* file; int e = cancel_file(r, s, flags, &file); if (e) return e;
    int64_t result = cancel_matching(r, s, flags, user_data, file, self);
    if (file) fd_unpin(file);
    return result;
}
static int64_t poll_remove(struct iou_ring* r, const struct sqe* s) {
    uint32_t flags = s->len;
    if (s->buf_index || s->file_index || (flags & ~7u)) return -22;
    for (struct iou_req* q = r->reqs; q; q = q->next) {
        if (q->op != OP_POLL_ADD || q->sqe.user_data != s->addr || q->state != RQ_POLL) continue;
        if (!(flags & 6)) { cancel_one(q); return 0; }
        if (flags & 2) { q->events = s->op_flags & 0xFFFF; kick(q); }   /* IORING_POLL_UPDATE_EVENTS */
        if (flags & 4) q->sqe.user_data = s->off;                                             /* IORING_POLL_UPDATE_USER_DATA */
        q->multishot = (flags & 1) != 0;
        task_wake_channel(r); return 0;
    }
    return -2;
}
static int64_t timeout_remove(struct iou_ring* r, const struct sqe* s) {
    uint32_t flags = s->op_flags; uint64_t value = 0;
    if (flags & (T_UPDATE | T_LINK_UPDATE)) { int e = timespec_ns(s->off, &value); if (e) return e; }
    for (struct iou_req* q = r->reqs; q; q = q->next) {
        if (q->state != RQ_TIMEOUT || q->sqe.user_data != s->addr) continue;
        if ((q->op == OP_LINK_TIMEOUT) != ((flags & T_LINK_UPDATE) != 0) && (flags & (T_UPDATE | T_LINK_UPDATE))) continue;
        if (!(flags & (T_UPDATE | T_LINK_UPDATE))) { if (q->op == OP_LINK_TIMEOUT) continue; cancel_one(q); return 0; }
        q->tflags = (q->tflags & ~(T_ABS | T_BOOTTIME | T_REALTIME)) | (flags & (T_ABS | T_BOOTTIME | T_REALTIME));
        q->interval = value; q->deadline = deadline_for(value, q->tflags); timeout_armed(r, q->deadline); task_wake_channel(r); return 0;
    }
    return -2;
}

/* ---- MSG_RING ---- */
static int64_t msg_ring(struct iou_req* q, const struct sqe* s, struct open_file* target_file) {
    struct iou_ring* r = q ? q->ring : NULL; struct iou_ring* t = fd_object(target_file, &ring_operations);
    if (!t) return -77;
    if (t->disabled || t->dead) return -77;
    uint32_t flags = s->op_flags;
    if (flags & ~3u) return -22;
    if (s->addr == 0) {   /* IORING_MSG_DATA */
        if (s->file_index && !(flags & 2)) return -22;
        post(t, s->off, (int32_t)s->len, flags & 2 ? s->file_index : 0, false); return 0;
    }
    if (s->addr != 1 || !r) return -22;   /* IORING_MSG_SEND_FD (needs a source ring) */
    if (t == r || (flags & 2)) return -22;
    if (!r->files || s->addr3 >= r->nfiles || !r->files[s->addr3]) return -9;
    if (!t->files) return -6;
    struct open_file* f = r->files[s->addr3];
    int slot = s->file_index == FILE_INDEX_ALLOC ? file_alloc_slot(t) : s->file_index - 1 < t->nfiles ? (int)(s->file_index - 1) : -22;
    if (slot < 0) return slot;
    fd_pin(f); file_slot_set(t, (uint32_t)slot, f, 0);
    if (!(flags & 1)) post(t, s->off, s->file_index == FILE_INDEX_ALLOC ? slot : (int32_t)s->len, 0, false);
    return s->file_index == FILE_INDEX_ALLOC ? slot : 0;
}

/* ---- the pump: armed polls and due timeouts of the caller's process ---- */
static void timeouts_by_count(struct iou_ring* r) {
    for (uint64_t seen = ~r->cq_events; r->timeouts_by_count && seen != r->cq_events;) {   /* again when a chain went on and completed more */
        seen = r->cq_events;
        for (struct iou_req* q = walk_first(r); q; q = walk_next(q))
            if (q->state == RQ_TIMEOUT && q->target && r->cq_events >= q->target) complete(q, 0, 0, false);
    }
}
/* Due timeouts fire (whichever process armed them: a timeout only posts CQEs and cancels); r->next_timeout becomes
 * the earliest one left. */
static void expire_timeouts(struct iou_ring* r, uint64_t now) {
    uint64_t earliest = ~0ULL, yields = task_yields(); r->next_timeout = ~0ULL;   /* timeouts armed meanwhile (a fired one's hard-linked next, a multishot one) lower it */
    for (struct iou_req* q = walk_first(r); q; q = walk_next(q)) {
        if (q->state != RQ_TIMEOUT || !q->deadline) continue;
        if (now >= q->deadline) timeout_fire(q); else if (q->deadline < earliest) earliest = q->deadline;
    }
    if (earliest < r->next_timeout) r->next_timeout = earliest;
    if (task_yields() != yields) task_wake_channel(r);   /* it slept (a file was closed): others began to wait without a deadline */
}
static void pump(struct iou_ring* r) {
    uint32_t pid = task_pid();
    for (struct iou_wq* w = r->wqs; w; w = w->next)   /* cancelling a request ended the last worker of a queue (task_io_worker_zap) */
        if (w->pid == pid) { if (w->head && !w->head->deferred && !w->blockers && !task_exiting()) spawn(w, false); break; }
    futex_completions(r);   /* abi3b */
    waitid_retries(r);      /* abi3b */
    timeouts_by_count(r);
    uint64_t now = now_ns();
    if (now >= r->next_timeout) expire_timeouts(r, now);
    unsigned budget = 4096;   /* bounded work per call: the rest wakes a worker again */
    struct iou_req* q;
    bool batch = notify_batch(r);   /* abi3b: the ring's pollers told once per batch (notify_pollers) */
again:
    q = r->kick_head;
    while (q && budget) {
        if ((q->pid && q->pid != pid) || q->state != RQ_POLL) {   /* another process's (its own threads pump it), or no longer waiting */
            struct iou_req* next = q->knext;
            if (q->state != RQ_POLL && q->state != RQ_RUNNING && q->state != RQ_ISSUING) unkick(q);   /* (a wake-up during an attempt stays) */
            q = next; continue;
        }
        budget--; unkick(q);
        if (q->finished) { poll_disarm(q); q->sflags |= SQE_CQE_SKIP_SUCCESS; complete(q, 0, 0, false); q = r->kick_head; continue; }
        uint32_t ready = fd_ready(q->file) & poll_mask(q);
        if (q->op == OP_POLL_ADD) { ready |= q->wake_mask; q->wake_mask = 0; }   /* what the wake-up saw counts */
        if (ready) {
            if (q->op == OP_POLL_ADD) {
                if (!q->multishot) { poll_disarm(q); complete(q, (int32_t)ready, 0, false); }
                else mshot_post(q, (int32_t)ready, 0);
            } else {
                q->state = RQ_ISSUING;
                int64_t res = run(q, true);
                if (settle(q, res, true) && q->multishot && q->state == RQ_POLL && res >= 0) kick(q);   /* until -EAGAIN */
            }
        }
        q = r->kick_head;   /* completions may have freed anything: from the head again */
    }
    if (notify_release(r, batch) && r->kick_head && budget) { batch = notify_batch(r); goto again; }   /* abi3b: what that woke */
    if (q) task_wake_channel(r);
    timeouts_by_count(r);
    if ((r->setup & SETUP_DEFER_TASKRUN) && (r->setup & SETUP_TASKRUN_FLAG) && !r->dfr && !r->kick_head) sq_flag(r, SQ_TASKRUN, false);   /* abi3b */
}

/* abi3b: Linux task_work - wake-ups of this process's requests on its other rings (a poll of this ring's fd...) are
 * run before io_uring_enter returns, not by a poller later (liburing poll.t test_disabled_ring_lazy_polling polls a
 * DEFER_TASKRUN ring from a second ring and looks at once after io_uring_submit). */
static void task_work_rings(struct iou_ring* entered) {
    uint32_t pid = task_pid();
    struct iou_ring* o = rings; if (o) ring_get(o);
    while (o) {   /* a pump may sleep: a reference keeps this ring, and with it its place in the list (as task_cancel) */
        bool mine = false;
        if (o != entered && !o->dead) for (struct iou_req* q = o->kick_head; q && !mine; q = q->knext) mine = q->pid == pid;
        if (mine) pump(o);
        struct iou_ring* next = o->next_ring; if (next) ring_get(next);
        ring_put(o); o = next;
    }
}
/* ---- workers ---- */
static void worker_main(void* argument) {
    struct iou_wq* w = (void*)((uintptr_t)argument & ~(uintptr_t)1); bool poller = (uintptr_t)argument & 1;
    struct iou_ring* r = w->ring; uint64_t idle_since = now_ns();
    task_set_in_call(true);   /* as a system call's handler: its user accesses keep the big lock (page_waited), what it looks up stays */
    while (!task_exiting() && !r->dead) {
        fd_call_end(0); pump(r); if (r->dead) break;
        struct iou_req* q = w->head;
        while (q && poller && !q->deferred) q = q->qnext;
        if (q) {
            req_unlink_wq(q);
            if (q->deferred) {   /* issued from another process: issue it here, in its own */
                q->deferred = false; q->state = RQ_ISSUING;
                int e = prep_files(q); if (e) complete(q, e, 0, true); else execute(q);
                idle_since = now_ns(); continue;
            }
            q->state = RQ_RUNNING; q->worker = task_tid();
            bool nowait = stream(q->file) && (op_info[q->op] & (F_IN | F_OUT)) && !(op_info[q->op] & F_BLOCK);
            int64_t res = q->cancelled ? -125 : run(q, nowait);
            q->worker = 0;
            if (q->cancelled && (res == -4 || res >= 0)) res = -125;
            q->state = RQ_ISSUING; settle(q, res, nowait || (res == -11 && stream(q->file) && !(op_info[q->op] & F_BLOCK)));
            idle_since = now_ns(); continue;
        }
        uint64_t now = now_ns(), deadline = idle_since + 5 * NSEC;
        if (now >= deadline) {   /* idle for 5 s: exit unless requests of this process still wait */
            bool waiting; next_deadline(r, w->pid, &waiting);
            if (poller ? !waiting : !w->head) break;
            idle_since = now; deadline = now + 5 * NSEC;
        }
        if (r->next_timeout < deadline) deadline = r->next_timeout;
        if (!poller) w->idle++;
        ring_wait(r, deadline);
        if (!poller) w->idle--;
    }
    if (poller) w->poller = false; else w->blockers--;
    if (w->head) task_wake_channel(r);   /* (see pump) */
    ring_put(r);
}
static void sq_thread_main(void* argument);
static uint32_t submit(struct iou_ring* r, uint32_t want, int* error);

/* ---- ring lifetime ---- */
static void ring_cancel_all(struct iou_ring* r, uint32_t pid) {
    bool batch = notify_batch(r);   /* abi3b: one notification for all the -ECANCELED CQEs */
    for (bool again = true; again;) {   /* until nothing waits any more: a hard link goes on when the one before it is cancelled */
        again = false;
        for (struct iou_req* q = walk_first(r); q; q = walk_next(q)) {
            if (pid && q->pid != pid) continue;
            if (q->state == RQ_ISSUING) q->cancelled = true;   /* its thread does not let it wait again (settle) */
            if (!at_rest(q) || (q->state == RQ_RUNNING && q->cancelled) ||
                (q->state == RQ_TIMEOUT && q->op == OP_LINK_TIMEOUT && q->lt_target)) continue;   /* (a link timeout goes with its target) */
            if (cancel_one(q)) again = true;
        }
    }
    notify_release(r, batch);
}
/* The last reference. Closing the ring's files may sleep: first nobody finds the ring any more (iouring_task_exit walks the list). */
static void ring_put(struct iou_ring* r) {
    if (--r->refs) return;
    r->dead = true;
    for (struct iou_ring** link = &rings; *link; link = &(*link)->next_ring) if (*link == r) { *link = r->next_ring; break; }
    struct open_file* evfd = r->evfd; r->evfd = NULL; if (evfd) fd_unpin(evfd);
    if (r->files) files_free(r);
    bufs_free(r);
    while (r->groups) group_drop(r, r->groups);
    for (uint32_t i = 0; i < r->npers; i++) if (r->pers[i]) creds_free(r, r->pers[i]);
    ring_free(r, r->pers, (uint64_t)r->npers * 8);
    while (r->wqs) { struct iou_wq* w = r->wqs; r->wqs = w->next; ring_free(r, w, sizeof(*w)); }
    while (r->ovf) { struct ovf* o = r->ovf; r->ovf = o->next; ring_free(r, o, sizeof(*o)); }
    while (r->dfr) { struct ovf* o = r->dfr; r->dfr = o->next; ring_free(r, o, sizeof(*o)); }   /* abi3b */
    region_free(r->rmem, r->rpage, r->rpages); region_free(r->smem, r->spage, r->spages);
    ring_uncharge(r, r->charged); kfree(r, sizeof(*r));
}
static struct iou_req* defer_pop(struct iou_ring* r) {
    struct iou_req* q = r->defer; r->defer = q->qnext; if (!r->defer) r->defer_tail = NULL;
    q->qnext = NULL; return q;
}
static void ring_release(void* object) {
    struct iou_ring* r = object;
    r->dead = true; ring_get(r);
    while (r->defer) cancel_chain(defer_pop(r));
    ring_cancel_all(r, 0);
    if (r->sq_tid) task_io_worker_zap(r->sq_tid);
    task_wake_channel(r); event_source_changed(r, 0);
    ring_put(r);   /* the extra reference */
    ring_put(r);   /* the description's */
}
static uint32_t ring_ready(void* object) {
    struct iou_ring* r = object; uint32_t ready = 0;
    if (r->cq_tail != ld(r, R_CQ_HEAD) || r->ovf || r->dfr) ready |= 1;   /* abi3b: deferred work counts (Linux io_has_work) */
    if (ld(r, R_SQ_TAIL) - r->sq_head < r->sq_entries) ready |= 4;
    return ready;
}
static void* ring_source(void* object) { return object; }
static int64_t ring_io(void* object, const struct iovec64* v, unsigned count, uint64_t total, bool write, uint64_t flags) {
    (void)object; (void)v; (void)count; (void)total; (void)write; (void)flags; return -22;
}
static int ring_ioctl(void* object, uint64_t command, uint64_t argument, uint64_t flags) { (void)object; (void)command; (void)argument; (void)flags; return -25; }
static void ring_stat(void* object, struct linux_stat* stat) {
    (void)object; memset(stat, 0, sizeof(*stat)); stat->dev = 6; stat->nlink = 1; stat->mode = 0600;
    stat->uid = credentials_visible_id(credentials_kernel_id(credentials_current(), false, 1), false);
    stat->gid = credentials_visible_id(credentials_kernel_id(credentials_current(), true, 1), true); stat->block_size = 4096;
}
static const struct object_operations ring_operations = {ring_io, ring_ioctl, ring_ready, ring_source, ring_release, ring_stat};
bool iouring_descriptor(struct open_file* description) { return is_ring(description); }   /* ipc.c: SCM_RIGHTS refuses it */
struct memory_file* iouring_mapping(struct open_file* description, uint64_t* offset, uint64_t length) {
    struct iou_ring* r = fd_object(description, &ring_operations); if (!r || r->dead) return NULL;
    uint64_t at = *offset;
    if ((at == 0 || at == 0x8000000ULL) && length <= (uint64_t)r->rpages * 4096) { *offset = 0; return r->rmem; }
    if (at == 0x10000000ULL && length <= (uint64_t)r->spages * 4096) { *offset = 0; return r->smem; }
    if ((at & ~0xFFFF0000ULL) == 0 && at >= 0x80000000ULL && at < 0x100000000ULL) {   /* IORING_OFF_PBUF_RING | bgid << 16 */
        struct buf_group* g = group_find(r, (uint16_t)((at - 0x80000000ULL) >> 16));
        if (g && g->memory && length <= (uint64_t)g->page_count * 4096) { *offset = 0; return g->memory; }
    }
    return NULL;
}

/* ---- submission ---- */
static uint32_t sq_pending(struct iou_ring* r) { uint32_t n = ld(r, R_SQ_TAIL) - r->sq_head; return n > r->sq_entries ? r->sq_entries : n; }
static uint32_t submit(struct iou_ring* r, uint32_t want, int* error) {
    uint32_t n = sq_pending(r); if (want < n) n = want;   /* what the program adds from now on waits for the next call */
    struct iou_req *head = NULL, *tail = NULL; uint32_t done = 0, before = r->submitter; *error = 0;
    r->submitter = task_tid();
    while (done < n && !r->dead && sq_pending(r)) {   /* a request may sleep, and another thread submit the rest meanwhile */
        uint32_t index = r->setup & SETUP_NO_SQARRAY ? r->sq_head & (r->sq_entries - 1) : ld(r, r->array_off + (uint64_t)(r->sq_head & (r->sq_entries - 1)) * 4);
        r->sq_head++;
        if (index >= r->sq_entries) { __atomic_fetch_add(rp32(r, R_SQ_DROPPED), 1, __ATOMIC_SEQ_CST); break; }
        if (r->live == r->room && ring_charge(r, REQ_STEP * sizeof(struct iou_req))) r->room += REQ_STEP;
        struct iou_req* q = r->live < r->room ? kalloc(sizeof(*q)) : NULL;
        if (!q) { r->sq_head--; if (!done) *error = -11; break; }
        uint64_t off = (uint64_t)index * r->sqe_size;
        memcpy(&q->sqe, (uint8_t*)r->spage[off >> 12] + (off & 4095), sizeof(struct sqe));
        q->ring = r; ring_get(r); q->pid = task_pid(); q->op = q->sqe.opcode; q->sflags = q->sqe.flags;
        q->next = r->reqs; if (r->reqs) r->reqs->prev = q;
        r->reqs = q; r->live++; done++;
        int bad; do bad = prep_check(q); while (page_waited(bad));
        if (!bad && q->sqe.personality) q->creds = creds_copy(r, r->pers[q->sqe.personality - 1], &bad);
        else if (!bad && head && q->op != OP_LINK_TIMEOUT) bad = keep_creds(q);   /* the rest of a chain: whoever completes the one before issues it */
        if (bad) {   /* fails at once, with the chain it belongs to; submission stops (IORING_SETUP_SUBMIT_ALL: goes on) */
            if (head) { post(r, q->sqe.user_data, bad, 0, false); req_free(q); struct iou_req* h = head; head = tail = NULL; cancel_chain(h); }
            else complete(q, bad, 0, true);
            if (!(r->setup & SETUP_SUBMIT_ALL)) break;
            continue;
        }
        if (head) { tail->link = q; q->state = RQ_LINKWAIT; tail = q; }
        else head = tail = q;
        if (!(q->sflags & (SQE_IO_LINK | SQE_IO_HARDLINK))) { struct iou_req* h = head; head = tail = NULL; queue_chain(h); }
    }
    if (head) queue_chain(head);   /* a chain left open by the last SQE is submitted as is */
    issue_ready(r);
    st(r, R_SQ_HEAD, r->sq_head);
    r->submitter = before;
    if (done) task_wake_channel(r);
    return done;
}

/* ---- io_uring_setup ---- */
struct params {
    uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle, features, wq_fd, resv[3];
    uint32_t sq_off[8]; uint64_t sq_user; uint32_t cq_off[8]; uint64_t cq_user;
};
_Static_assert(sizeof(struct params) == 120, "io_uring_params ABI");
static uint32_t pow2(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }
static int64_t setup_call(uint32_t entries, uint64_t address) {
    struct params p;
    if (iouring_disabled == 2) return -1;
    if (iouring_disabled == 1 && !credentials_capable(credentials_current(), NULL, 21) &&
        (iouring_group < 0 || !credentials_in_group(credentials_current(), (uint32_t)iouring_group, false))) return -1;
    if (!accessible(address, sizeof(p), true) || copy_from_user(&p, (const void*)address, sizeof(p))) return -14;
    for (unsigned i = 0; i < 3; i++) if (p.resv[i]) return -22;
    if (p.flags & ~0x1FFFFu) return -22;
    if (p.flags & (0x4000u | 0x8000u | 0x20000u)) return -22;   /* NO_MMAP, REGISTERED_FD_ONLY, HYBRID_IOPOLL: not supported */
    if ((p.flags & SETUP_DEFER_TASKRUN) && !(p.flags & SETUP_SINGLE_ISSUER)) return -22;
    if ((p.flags & SETUP_TASKRUN_FLAG) && !(p.flags & (SETUP_COOP_TASKRUN | SETUP_DEFER_TASKRUN))) return -22;
    if ((p.flags & SETUP_SQPOLL) && (p.flags & (SETUP_COOP_TASKRUN | SETUP_TASKRUN_FLAG | SETUP_DEFER_TASKRUN))) return -22;
    if ((p.flags & SETUP_SQ_AFF) && !(p.flags & SETUP_SQPOLL)) return -22;
    if ((p.flags & SETUP_SQ_AFF) && p.sq_thread_cpu >= cpu_count) return -22;
    if (p.flags & SETUP_ATTACH_WQ) { struct open_file* f = fd_peek(p.wq_fd); if (!f) return -9; if (!is_ring(f)) return -22; }
    if (!entries) return -22;
    if (entries > 32768) { if (!(p.flags & SETUP_CLAMP)) return -22; entries = 32768; }
    uint32_t sq = pow2(entries), cq = 2 * sq;
    if (p.flags & SETUP_CQSIZE) {
        if (!p.cq_entries) return -22;
        if (p.cq_entries > 65536) { if (!(p.flags & SETUP_CLAMP)) return -22; p.cq_entries = 65536; }
        cq = pow2(p.cq_entries); if (cq < sq) return -22;
    }
    struct iou_ring* r = kalloc(sizeof(*r)); if (!r) return -12;
    r->refs = 1; r->setup = p.flags; r->sq_entries = sq; r->cq_entries = cq; r->next_timeout = ~0ULL; r->uid = task_kernel_uid();
    r->cqe_size = p.flags & SETUP_CQE32 ? 32 : 16; r->sqe_size = p.flags & SETUP_SQE128 ? 128 : 64;
    r->array_off = R_CQES + cq * r->cqe_size;
    uint64_t ring_bytes = r->array_off + (p.flags & SETUP_NO_SQARRAY ? 0 : (uint64_t)sq * 4);
    if (!ring_charge(r, sizeof(*r) + PAGES_OF(ring_bytes) + PAGES_OF((uint64_t)sq * r->sqe_size))) { kfree(r, sizeof(*r)); return -12; }
    r->rmem = region_alloc(ring_bytes, &r->rpage, &r->rpages);
    r->smem = r->rmem ? region_alloc((uint64_t)sq * r->sqe_size, &r->spage, &r->spages) : NULL;
    if (!r->smem) { region_free(r->rmem, r->rpage, r->rpages); ring_uncharge(r, r->charged); kfree(r, sizeof(*r)); return -12; }
    *rp32(r, R_SQ_MASK) = sq - 1; *rp32(r, R_CQ_MASK) = cq - 1; *rp32(r, R_SQ_ENTRIES) = sq; *rp32(r, R_CQ_ENTRIES) = cq;
    r->owner = task_pid(); r->disabled = (p.flags & SETUP_R_DISABLED) != 0;
    if ((p.flags & SETUP_SINGLE_ISSUER) && !r->disabled) r->issuer = task_tid();
    r->wq_max[0] = sq < 4 * cpu_count ? sq : 4 * cpu_count; r->wq_max[1] = 64;
    r->sq_idle_ms = p.sq_thread_idle ? p.sq_thread_idle : 1000;
    r->next_ring = rings; rings = r;
    int fd = fd_create_object(&ring_operations, r, 2 | 0x80000, "anon_inode:[io_uring]");
    if (fd < 0) { r->refs = 1; ring_put(r); return fd; }
    if ((p.flags & SETUP_SQPOLL) && !r->disabled) {
        ring_get(r); int e = task_io_worker(sq_thread_main, r, "iou-sqp", true);
        if (e < 0) { ring_put(r); fd_close((uint64_t)fd); return e; }
    }
    p.sq_entries = sq; p.cq_entries = cq; p.features = FEATURES;
    uint32_t sq_off[8] = {R_SQ_HEAD, R_SQ_TAIL, R_SQ_MASK, R_SQ_ENTRIES, R_SQ_FLAGS, R_SQ_DROPPED, p.flags & SETUP_NO_SQARRAY ? 0 : r->array_off, 0};
    uint32_t cq_off[8] = {R_CQ_HEAD, R_CQ_TAIL, R_CQ_MASK, R_CQ_ENTRIES, R_CQ_OVERFLOW, R_CQES, R_CQ_FLAGS, 0};
    memcpy(p.sq_off, sq_off, sizeof(sq_off)); memcpy(p.cq_off, cq_off, sizeof(cq_off)); p.sq_user = p.cq_user = 0;
    if (copy_to_user((void*)address, &p, sizeof(p))) { fd_close((uint64_t)fd); return -14; }
    return fd;
}
static void sq_thread_main(void* argument) {
    struct iou_ring* r = argument; uint64_t last = now_ns();
    r->sq_tid = task_tid(); task_set_in_call(true);   /* as worker_main */
    while (!task_exiting() && !r->dead) {
        fd_call_end(0);
        if (sq_pending(r) && !r->disabled) { int e; submit(r, ~0u, &e); last = now_ns(); task_sched_yield(); continue; }
        pump(r);
        if (now_ns() - last >= (uint64_t)r->sq_idle_ms * 1000000ULL) {
            sq_flag(r, SQ_NEED_WAKEUP, true); __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (sq_pending(r)) { sq_flag(r, SQ_NEED_WAKEUP, false); continue; }
            uint64_t deadline = r->next_timeout == ~0ULL ? 0 : r->next_timeout;
            r->sq_sleeping = true; ring_wait(r, deadline); r->sq_sleeping = false;
            sq_flag(r, SQ_NEED_WAKEUP, false); last = now_ns(); continue;
        }
        task_wait_until(r, now_ns() + 1000000ULL);
    }
    r->sq_tid = 0; ring_put(r);
}

/* ---- registered ring fds (IORING_REGISTER_RING_FDS, per thread) ---- */
struct regrings { struct regrings* next; uint32_t tid; struct open_file* f[MAX_RING_FDS]; };
static struct regrings* regrings;
static struct regrings* regrings_of(uint32_t tid, bool create) {
    for (struct regrings* g = regrings; g; g = g->next) if (g->tid == tid) return g;
    if (!create) return NULL;
    struct regrings* g = kalloc(sizeof(*g)); if (!g) return NULL;
    g->tid = tid; g->next = regrings; regrings = g; return g;
}
static struct iou_ring* ring_lookup(uint64_t fd, bool registered, struct open_file** file) {
    struct open_file* f;
    if (registered) { struct regrings* g = regrings_of(task_tid(), false); f = g && fd < MAX_RING_FDS ? g->f[fd] : NULL; }
    else f = fd_peek(fd);
    if (file) *file = f;   /* (the callers pin it) */
    return f ? fd_object(f, &ring_operations) : NULL;
}
/* process.c: a thread exits (its registered ring fds go) or, last_user, the process's requests are cancelled
 * (exit, exec). */
static bool exit_keeps(struct iou_req* q) {
    if ((q->file && is_ring(q->file)) || (q->file2 && is_ring(q->file2))) return false;
    return (q->op == OP_TIMEOUT && q->state == RQ_TIMEOUT) || (q->op == OP_POLL_ADD && q->state == RQ_POLL && !q->link);
}
static void task_cancel(uint32_t tid, uint32_t pid, bool last_user, bool all);
void iouring_task_exec(uint32_t tid, uint32_t pid) { task_cancel(tid, pid, true, true); }
void iouring_task_exit(uint32_t tid, uint32_t pid, bool last_user) { task_cancel(tid, pid, last_user, false); }
static void task_cancel(uint32_t tid, uint32_t pid, bool last_user, bool all) {
    for (struct regrings** link = &regrings; *link; link = &(*link)->next) if ((*link)->tid == tid) {
        struct regrings* g = *link; *link = g->next;
        for (unsigned i = 0; i < MAX_RING_FDS; i++) if (g->f[i]) fd_unpin(g->f[i]);
        kfree(g, sizeof(*g)); break;
    }
    if (!last_user) return;
    struct iou_ring* r = rings; if (r) ring_get(r);
    while (r) {   /* cancelling may sleep: a reference keeps this ring, and with it its place in the list */
        if (!all) for (struct iou_req* q = r->reqs; q; q = q->next) if (q->pid == pid && exit_keeps(q)) q->pid = 0;   /* orphaned: any pump */
        ring_cancel_all(r, pid); task_wake_channel(r);
        struct iou_ring* next = r->next_ring; if (next) ring_get(next);
        ring_put(r); r = next;
    }
}

/* ---- io_uring_enter ---- */
static int64_t enter_call(struct registers* a) {
    uint64_t fd = a->rdi, argp = a->r8, argsz = a->r9; uint32_t to_submit = (uint32_t)a->rsi, min_complete = (uint32_t)a->rdx, flags = (uint32_t)a->r10;
    if (flags & ~0x3Fu) return -22;
    struct open_file* file; struct iou_ring* r = ring_lookup(fd, flags & 16, &file);
    if (!file) return -9;
    if (!r) return -95;   /* EOPNOTSUPP: not an io_uring descriptor */
    if (r->disabled) return -77;
    if (r->issuer && r->issuer != task_tid() && ((to_submit && !(r->setup & SETUP_SQPOLL)) || ((flags & 1) && (r->setup & SETUP_DEFER_TASKRUN)))) return -17;
    fd_pin(file); ring_get(r);
    uint32_t outer_enter = r->enter_tid; r->enter_tid = task_tid();   /* abi3b: completions posted inside this call go to the CQ */
    int64_t submitted = 0, result = 0;
    flush_overflow(r);
    if (r->setup & SETUP_SQPOLL) {
        if (flags & 2) task_wake_channel(r);   /* IORING_ENTER_SQ_WAKEUP */
        if (flags & 4) while (!r->dead && sq_pending(r) >= r->sq_entries) { if (task_wait_until(r, now_ns() + 1000000ULL) == -4) break; }
        submitted = to_submit;
    } else if (to_submit) {
        int error; submitted = submit(r, to_submit, &error);
        if (!submitted && error) result = error;
    }
    if ((flags & 1) && !result && !(!(r->setup & SETUP_SQPOLL) && to_submit && submitted != to_submit)) {   /* a short submission returns at once (Linux) */
        uint64_t deadline = 0, sigmask = 0, sigsize = 0;
        if (flags & 8) {   /* IORING_ENTER_EXT_ARG: struct io_uring_getevents_arg */
            uint64_t arg[3];
            if (argsz != 24) { result = -22; goto out; }
            if (!accessible(argp, 24, false) || copy_from_user(arg, (const void*)argp, 24)) { result = -14; goto out; }
            sigmask = arg[0]; sigsize = (uint32_t)arg[1];
            if (arg[2]) {
                uint64_t value; int e = timespec_ns(arg[2], &value); if (e) { result = e; goto out; }
                deadline = flags & 32 ? value : value > ~0ULL - now_ns() ? ~0ULL : now_ns() + value;   /* IORING_ENTER_ABS_TIMER */
                if (!deadline) deadline = 1;
            }
        } else if (argp) { sigmask = argp; sigsize = argsz; }
        if (sigmask) { int e = signals_wait_mask(sigmask, sigsize); if (e) { result = e; goto out; } }
        if (min_complete > r->cq_entries) min_complete = r->cq_entries;
        for (;;) {
            flush_deferred(r);   /* abi3b: DEFER_TASKRUN work runs here */
            flush_overflow(r); pump(r);
            if (r->cq_tail - ld(r, R_CQ_HEAD) >= min_complete) break;
            if (r->dead) break;
            if (deadline && now_ns() >= deadline) { result = -62; break; }
            uint64_t wake = r->next_timeout == ~0ULL ? 0 : r->next_timeout;
            if (!wake || (deadline && deadline < wake)) wake = deadline;
            r->enter_tid = outer_enter;   /* (asleep: completions defer as usual) */
            int e = ring_wait(r, wake);
            r->enter_tid = task_tid();
            if (e == -4) { result = -4; break; }
        }
    }
out:
    r->enter_tid = outer_enter;
    task_work_rings(r);   /* abi3b */
    ring_put(r); fd_unpin(file);
    return submitted ? submitted : result;
}

/* ---- io_uring_register ---- */
static int64_t probe(uint64_t address, uint32_t count) {
    if (count > OP_LAST) count = OP_LAST;
    uint64_t bytes = 16 + (uint64_t)count * 8; uint8_t zero[64];
    if (!accessible(address, bytes, true)) return -14;
    for (uint64_t at = 0; at < bytes; at += sizeof(zero)) {
        uint64_t part = bytes - at < sizeof(zero) ? bytes - at : sizeof(zero);
        if (copy_from_user(zero, (const void*)(address + at), part)) return -14;
        for (uint64_t i = 0; i < part; i++) if (zero[i]) return -22;
    }
    uint8_t head[16] = {OP_LAST - 1, (uint8_t)(count < OP_LAST ? count : OP_LAST)};
    if (copy_to_user((void*)address, head, 16)) return -14;
    for (uint32_t i = 0; i < count && i < OP_LAST; i++) {
        uint8_t op[8] = {(uint8_t)i, 0, (uint8_t)(op_info[i] & F_OK ? 1 : 0), 0};
        if (copy_to_user((void*)(address + 16 + i * 8ULL), op, 8)) return -14;
    }
    return 0;
}
static int64_t pbuf_register(struct iou_ring* r, uint64_t address, uint32_t nr, bool remove) {
    struct { uint64_t ring_addr; uint32_t ring_entries; uint16_t bgid, flags; uint64_t resv[3]; } reg;
    if (nr != 1) return -22;
    if (!accessible(address, sizeof(reg), false) || copy_from_user(&reg, (const void*)address, sizeof(reg))) return -14;
    if (reg.resv[0] || reg.resv[1] || reg.resv[2]) return -22;
    struct buf_group* g = group_find(r, reg.bgid);
    if (remove) {
        if (reg.flags || reg.ring_addr || reg.ring_entries) return -22;
        if (!g) return -2;
        if (!g->ring) return -22;
        group_drop(r, g); return 0;
    }
    if (reg.flags & ~1u) return -22;   /* IOU_PBUF_RING_MMAP (IOU_PBUF_RING_INC: not supported) */
    if (!reg.ring_entries || reg.ring_entries > 32768 || (reg.ring_entries & (reg.ring_entries - 1))) return -22;
    if (g) { if (g->ring || g->count) return -17; }
    bool mapped = reg.flags & 1;
    if (mapped ? reg.ring_addr != 0 : (!reg.ring_addr || (reg.ring_addr & 4095))) return -22;
    uint64_t bytes = (uint64_t)reg.ring_entries * 16;
    if (!mapped && !accessible(reg.ring_addr, bytes, true)) return -14;
    struct buf_group* fresh = group_new(r, reg.bgid); if (!fresh) return -12;   /* not the empty old one: a request may still hold one of its buffers */
    fresh->ring = true; fresh->entries = reg.ring_entries; fresh->ring_addr = reg.ring_addr;
    if (mapped) {
        if (!ring_charge(r, PAGES_OF(bytes))) { group_drop(r, fresh); return -12; }
        fresh->charged += PAGES_OF(bytes); fresh->memory = region_alloc(bytes, &fresh->pages, &fresh->page_count);
        if (!fresh->memory) { group_drop(r, fresh); return -12; }
    }
    if (g) group_drop(r, g);
    return 0;
}
static int64_t restrictions(struct iou_ring* r, uint64_t address, uint32_t count) {
    if (!r->disabled) return -77;
    if (r->restricted) return -16;
    if (!count || count > 4096) return -22;
    uint64_t reg[4] = {0}, ops = 0; uint8_t allowed = 0, required = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t e[16]; if (copy_from_user(e, (const void*)(address + i * 16ULL), 16)) return -14;
        uint16_t kind; memcpy(&kind, e, 2);
        for (unsigned k = 3; k < 16; k++) if (e[k]) return -22;
        switch (kind) {
        case 0: reg[e[2] / 64] |= 1ULL << (e[2] % 64); break;   /* IORING_RESTRICTION_REGISTER_OP */
        case 1: if (e[2] >= 64) return -22; ops |= 1ULL << e[2]; break;   /* SQE_OP */
        case 2: allowed = e[2]; break;   /* SQE_FLAGS_ALLOWED */
        case 3: required = e[2]; break;  /* SQE_FLAGS_REQUIRED */
        default: return -22;
        }
    }
    memcpy(r->reg_allowed, reg, sizeof(reg)); r->op_allowed = ops; r->flags_allowed = allowed | required; r->flags_required = required;
    r->restricted = true; return 0;
}
static int64_t ring_fds(uint64_t address, uint32_t count, bool add) {
    if (count > MAX_RING_FDS) return -22;
    struct regrings* g = regrings_of(task_tid(), add); if (!g) return add ? -12 : 0;
    int64_t done = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t u[4]; if (copy_from_user(u, (const void*)(address + i * 16ULL), 16)) return done ? done : -14;
        uint32_t offset = u[0]; int32_t fd = (int32_t)u[2];
        if (u[1]) return done ? done : -22;
        if (!add) {
            if (offset >= MAX_RING_FDS) return done ? done : -22;
            struct open_file* old = g->f[offset]; g->f[offset] = NULL; if (old) fd_unpin(old);
            done++; continue;
        }
        struct open_file* f = fd_peek((uint64_t)(int64_t)fd); if (!f || !is_ring(f)) return done ? done : -9;
        if (offset == 0xFFFFFFFFu) { for (offset = 0; offset < MAX_RING_FDS && g->f[offset]; offset++) {} if (offset == MAX_RING_FDS) return done ? done : -16; }
        else if (offset >= MAX_RING_FDS) return done ? done : -22;
        struct open_file* old = g->f[offset]; fd_pin(f); g->f[offset] = f; u[0] = offset; if (old) fd_unpin(old);
        if (copy_to_user((void*)(address + i * 16ULL), u, 4)) return done ? done : -14;
        done++;
    }
    return done;
}
static int64_t sync_cancel(struct iou_ring* r, uint64_t address) {
    struct { uint64_t addr; int32_t fd; uint32_t flags; int64_t ts[2]; uint8_t opcode, pad[7]; uint64_t pad2[3]; } c;
    if (!accessible(address, sizeof(c), false) || copy_from_user(&c, (const void*)address, sizeof(c))) return -14;
    if (c.pad2[0] || c.pad2[1] || c.pad2[2]) return -22;
    for (unsigned i = 0; i < 7; i++) if (c.pad[i]) return -22;
    if (c.flags & ~0x3Fu) return -22;
    uint64_t deadline = 0;
    if (c.ts[0] != -1 || c.ts[1] != -1) {
        if (c.ts[0] < 0 || c.ts[1] < 0 || c.ts[1] >= (int64_t)NSEC) return -22;
        deadline = (uint64_t)c.ts[0] >= (~0ULL - now_ns()) / NSEC - 1 ? ~0ULL : now_ns() + (uint64_t)c.ts[0] * NSEC + (uint64_t)c.ts[1];
    }
    struct sqe s; memset(&s, 0, sizeof(s)); s.fd = c.fd; s.len = c.opcode;
    struct open_file* file; int64_t result = cancel_file(r, &s, c.flags, &file), outcome = -2; if (result) return result;
    for (bool first = true;; first = false) {   /* cancel, then wait until the running ones it interrupted are gone */
        result = cancel_matching(r, &s, c.flags, c.addr, file, NULL);
        if (first) outcome = result;
        bool left = false;
        for (struct iou_req* q = r->reqs; q && !left; q = q->next) left = q->state == RQ_RUNNING && q->cancelled && cancel_match(&s, c.flags, c.addr, file, q);
        if (result != -114 && !left) { result = outcome >= 0 || first ? outcome : 0; break; }   /* abi3b: the first pass's count (futex/waitid: 1) */
        if (deadline && now_ns() >= deadline) { result = -62; break; }
        if (task_wait_until(r, deadline ? deadline : now_ns() + 10000000ULL) == -4) { result = -4; break; }
    }
    if (file) fd_unpin(file);
    return result;
}
static int64_t register_call(struct registers* a) {
    uint64_t fd = a->rdi, arg = a->rdx; uint32_t opcode = (uint32_t)a->rsi, nr = (uint32_t)a->r10;
    bool registered = (opcode & 0x80000000u) != 0; opcode &= 0x7FFFFFFFu;
    if ((uint32_t)fd == 0xFFFFFFFFu && opcode != 31) return -22;   /* blind registration: only SEND_MSG_RING (Linux) */
    if ((uint32_t)fd == 0xFFFFFFFFu) {   /* IORING_REGISTER_SEND_MSG_RING without a ring */
        struct sqe s; if (nr != 1 || !accessible(arg, 64, false) || copy_from_user(&s, (const void*)arg, 64)) return nr != 1 ? -22 : -14;
        if (s.opcode != OP_MSG_RING || s.flags || s.addr) return -22;
        struct open_file* t = fd_lookup((uint64_t)(int64_t)s.fd); if (!t) return -9;
        return msg_ring(NULL, &s, t);
    }
    struct open_file* file; struct iou_ring* r = ring_lookup(fd, registered, &file);
    if (!file) return -9;
    if (!r) return -95;
    if (r->dead) return -77;
    if (r->restricted && !r->disabled && (opcode >= 256 || !(r->reg_allowed[opcode / 64] >> (opcode % 64) & 1))) return -13;
    fd_pin(file); ring_get(r);
    int64_t result;
    switch (opcode) {
    case 0: result = bufs_register(r, arg, nr, 0, false); break;   /* IORING_REGISTER_BUFFERS */
    case 1: result = arg || nr ? -22 : !r->bufs ? -6 : (bufs_free(r), 0); break;
    case 2: result = files_register(r, arg, nr, 0, false); break;   /* IORING_REGISTER_FILES */
    case 3: result = arg || nr ? -22 : !r->files ? -6 : (files_free(r), 0); break;
    case 4: case 7: {   /* IORING_REGISTER_EVENTFD(_ASYNC) */
        int32_t efd; if (nr != 1) { result = -22; break; }
        if (r->evfd) { result = -16; break; }
        if (!accessible(arg, 4, false) || copy_from_user(&efd, (const void*)arg, 4)) { result = -14; break; }
        struct open_file* e = fd_lookup((uint64_t)(int64_t)efd); if (!e) { result = -9; break; }
        if (!fd_counter(e)) { result = -22; break; }
        fd_pin(e); r->evfd = e; r->evfd_async = opcode == 7; result = 0; break;
    }
    case 5: {
        struct open_file* e = r->evfd; result = arg || nr ? -22 : !e ? -6 : 0;
        if (!result) { r->evfd = NULL; fd_unpin(e); }
        break;
    }
    case 6: {   /* IORING_REGISTER_FILES_UPDATE: struct io_uring_files_update */
        uint32_t u[4]; if (!nr) { result = -22; break; }
        if (!accessible(arg, 16, false) || copy_from_user(u, (const void*)arg, 16)) { result = -14; break; }
        if (u[1]) { result = -22; break; }
        result = files_update(r, u[0], (uint64_t)u[2] | (uint64_t)u[3] << 32, 0, nr); break;
    }
    case 8: result = probe(arg, nr); break;
    case 9: {   /* IORING_REGISTER_PERSONALITY */
        if (arg || nr) { result = -22; break; }
        uint32_t slot = 0; while (slot < r->npers && r->pers[slot]) slot++;
        if (slot >= 65535) { result = -16; break; }
        if (slot == r->npers) {
            uint32_t n = slot ? slot * 2 : 8; struct credentials** grown = ring_alloc(r, (uint64_t)n * 8); if (!grown) { result = -12; break; }
            if (r->pers) memcpy(grown, r->pers, (uint64_t)slot * 8);
            ring_free(r, r->pers, (uint64_t)slot * 8); r->pers = grown; r->npers = n;
        }
        int error; struct credentials* c = creds_copy(r, credentials_current(), &error);
        if (c) r->pers[slot] = c;
        result = c ? (int64_t)slot + 1 : error; break;
    }
    case 10: {
        struct credentials* c = arg || !nr || nr > r->npers ? NULL : r->pers[nr - 1]; result = c ? 0 : -22;
        if (c) { r->pers[nr - 1] = NULL; creds_free(r, c); }
        break;
    }
    case 11: result = restrictions(r, arg, nr); break;
    case 12: {   /* IORING_REGISTER_ENABLE_RINGS */
        if (arg || nr) { result = -22; break; }
        if (!r->disabled) { result = -77; break; }
        r->disabled = false; if (r->setup & SETUP_SINGLE_ISSUER) r->issuer = task_tid();
        result = 0;
        if (r->setup & SETUP_SQPOLL) { ring_get(r); int e = task_io_worker(sq_thread_main, r, "iou-sqp", true); if (e < 0) { ring_put(r); result = e; } }
        break;
    }
    case 13: case 15: {   /* IORING_REGISTER_FILES2 / BUFFERS2: struct io_uring_rsrc_register */
        uint32_t v[2]; uint64_t q[3];
        if (nr != 32) { result = -22; break; }
        if (!accessible(arg, 32, false) || copy_from_user(v, (const void*)arg, 8) || copy_from_user(q, (const void*)(arg + 8), 24)) { result = -14; break; }
        if (q[0] || (v[1] & ~1u)) { result = -22; break; }
        bool sparse = v[1] & 1; if (sparse && q[1]) { result = -22; break; }
        result = opcode == 13 ? files_register(r, q[1], v[0], q[2], sparse) : bufs_register(r, q[1], v[0], q[2], sparse);
        break;
    }
    case 14: case 16: {   /* IORING_REGISTER_FILES_UPDATE2 / BUFFERS_UPDATE: struct io_uring_rsrc_update2 */
        uint32_t u[8];
        if (nr != 32) { result = -22; break; }
        if (!accessible(arg, 32, false) || copy_from_user(u, (const void*)arg, 32)) { result = -14; break; }
        if (u[1] || u[7]) { result = -22; break; }
        uint64_t data = (uint64_t)u[2] | (uint64_t)u[3] << 32, tags = (uint64_t)u[4] | (uint64_t)u[5] << 32;
        result = opcode == 14 ? files_update(r, u[0], data, tags, u[6]) : bufs_update(r, u[0], data, tags, u[6]);
        break;
    }
    case 17: result = !arg || !nr ? -22 : accessible(arg, nr, false) ? 0 : -14; break;   /* IOWQ_AFF: accepted (no CPU binding) */
    case 18: result = arg || nr ? -22 : 0; break;
    case 19: {   /* IORING_REGISTER_IOWQ_MAX_WORKERS */
        uint32_t v[2]; if (nr != 2) { result = -22; break; }
        if (!accessible(arg, 8, true) || copy_from_user(v, (const void*)arg, 8)) { result = -14; break; }
        uint32_t old[2] = {r->wq_max[0], r->wq_max[1]}; uint64_t most = task_rlimit_soft(6); if (most > 0x10000) most = 0x10000;   /* RLIMIT_NPROC, as Linux */
        for (unsigned i = 0; i < 2; i++) if (v[i]) r->wq_max[i] = v[i] > most ? (uint32_t)most : v[i];
        result = copy_to_user((void*)arg, old, 8) ? -14 : 0; break;
    }
    case 20: case 21: result = ring_fds(arg, nr, opcode == 20); break;
    case 22: case 23: result = pbuf_register(r, arg, nr, opcode == 23); break;
    case 24: result = nr != 1 ? -22 : sync_cancel(r, arg); break;
    case 25: {   /* IORING_REGISTER_FILE_ALLOC_RANGE */
        uint32_t v[4]; if (nr) { result = -22; break; }
        if (!accessible(arg, 16, false) || copy_from_user(v, (const void*)arg, 16)) { result = -14; break; }
        if (v[2] || v[3]) { result = -22; break; }
        if ((uint64_t)v[0] + v[1] > 0xFFFFFFFFULL) { result = -75; break; }   /* check_add_overflow: EOVERFLOW */
        if (!r->files) { result = -6; break; }
        if ((uint64_t)v[0] + v[1] > r->nfiles) { result = -22; break; }
        r->alloc_lo = v[0]; r->alloc_hi = v[0] + v[1]; r->alloc_hint = v[0]; result = 0; break;
    }
    case 26: {   /* IORING_REGISTER_PBUF_STATUS */
        uint32_t v[10]; if (nr != 1) { result = -22; break; }
        if (!accessible(arg, 40, true) || copy_from_user(v, (const void*)arg, 40)) { result = -14; break; }
        for (unsigned i = 2; i < 10; i++) if (v[i]) { result = -22; goto done; }
        struct buf_group* g = group_find(r, (uint16_t)v[0]);
        if (!g || v[0] > 0xFFFF) { result = -2; break; }
        if (!g->ring) { result = -22; break; }
        v[1] = g->head; result = copy_to_user((void*)arg, v, 40) ? -14 : 0; break;
    }
    case 29: {   /* IORING_REGISTER_CLOCK */
        uint32_t v[4]; if (nr) { result = -22; break; }
        if (!accessible(arg, 16, false) || copy_from_user(v, (const void*)arg, 16)) { result = -14; break; }
        if (v[1] || v[2] || v[3] || (v[0] != 1 && v[0] != 7)) { result = -22; break; }
        r->clock = v[0]; result = 0; break;
    }
    case 30: {   /* IORING_REGISTER_CLONE_BUFFERS */
        uint32_t v[8]; if (nr != 1) { result = -22; break; }
        if (!accessible(arg, 32, false) || copy_from_user(v, (const void*)arg, 32)) { result = -14; break; }
        for (unsigned i = 2; i < 8; i++) if (v[i]) { result = -22; goto done; }
        if (v[1] & ~1u) { result = -22; break; }
        struct iou_ring* source = ring_lookup(v[0], v[1] & 1, NULL);
        if (!source) { result = -9; break; }
        if (source == r) { result = -22; break; }
        if (r->bufs) { result = -16; break; }
        if (!source->bufs) { result = -6; break; }
        struct rbuf* b = ring_alloc(r, (uint64_t)source->nbufs * sizeof(*b)); if (!b) { result = -12; break; }
        memcpy(b, source->bufs, (uint64_t)source->nbufs * sizeof(*b));
        for (uint32_t i = 0; i < source->nbufs; i++) b[i].tag = 0;
        r->bufs = b; r->nbufs = source->nbufs; r->locked = source->locked; result = 0; break;
    }
    case 31: {   /* IORING_REGISTER_SEND_MSG_RING (through this ring's fd: as without one) */
        struct sqe s; if (nr != 1 || !accessible(arg, 64, false) || copy_from_user(&s, (const void*)arg, 64)) { result = nr != 1 ? -22 : -14; break; }
        if (s.opcode != OP_MSG_RING || s.flags || s.addr) { result = -22; break; }
        struct open_file* t = fd_lookup((uint64_t)(int64_t)s.fd); result = t ? msg_ring(NULL, &s, t) : -9; break;
    }
    case 27: case 28: result = -22; break;   /* NAPI busy polling: not configured */
    default: result = -22; break;
    }
done:
    ring_put(r); fd_unpin(file);
    return result;
}
int64_t iouring_call(struct registers* a) {
    switch (a->rax) {
    case 425: return setup_call((uint32_t)a->rdi, a->rsi);
    case 426: return enter_call(a);
    case 427: return register_call(a);
    }
    return -38;
}
unsigned iouring_objects(void) { unsigned n = 0; for (struct iou_ring* r = rings; r; r = r->next_ring) n++; return n; }
