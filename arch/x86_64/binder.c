/* Android binder IPC: /dev/binder, /dev/hwbinder and /dev/vndbinder with the user ABI of the Linux binder driver
 * (include/uapi/linux/android/binder.h, protocol version 8, 64-bit), so Android's libbinder, servicemanager,
 * hwservicemanager and AIDL/HIDL services run unmodified (Android round, phase 1).
 *
 * Each device node is its own binder context with its own context manager (handle 0). An open description is a
 * binder process (struct proc): its threads (by tid), the nodes it owns (local binder objects), the refs (handles) it
 * holds on other processes' nodes, and a receive area the process maps read-only; the kernel copies each incoming
 * transaction into a buffer of that area and hands user space a pointer to it (BC_FREE_BUFFER gives it back).
 * Covered: BC_TRANSACTION/BC_REPLY (+ _SG), nested calls routed back to the waiting thread, one-way calls
 * serialized per node, object translation (binder <-> handle, weak and strong), file descriptors (BINDER_TYPE_FD and
 * FDA, installed O_CLOEXEC in the receiver when it reads the transaction), scatter-gather buffers (BINDER_TYPE_PTR
 * with parent fixups), node reference counting with BR_INCREFS/BR_ACQUIRE/BR_RELEASE/BR_DECREFS, death
 * notifications, BR_SPAWN_LOOPER, poll/epoll, BINDER_GET_NODE_INFO_FOR_REF, BINDER_GET_NODE_DEBUG_INFO,
 * BINDER_GET_EXTENDED_ERROR, and process/thread teardown (pending callers get BR_DEAD_REPLY).
 * Not covered (shortcuts): SELinux security contexts (BR_TRANSACTION, never BR_TRANSACTION_SEC_CTX: libbinder then
 * reports no calling SID), BINDER_FREEZE (EINVAL: Android's freezer reports itself unsupported), priority
 * inheritance, binderfs, oneway-spam detection (accepted, never reported).
 *
 * Locking: every entry runs under the big kernel lock. A thread only loses it while it waits for work
 * (task_wait_channel) and where the last reference to a file goes (fixups_release). A transaction is staged in two
 * steps: first everything it takes from the caller's memory is copied into kernel pages, then the target is resolved,
 * its buffer allocated, the objects translated in the kernel's copy, the finished bytes put into the receive area and
 * the work queued without any sleep in between.
 *
 * The receive area belongs to the receiver: the kernel only writes to it. Its owner can never make the mapping
 * writable (kernel.c memory_map, memory_protect), and still nothing in it is read back: what an object of a delivered
 * buffer refers to is remembered in struct buffer. */
#include "native.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

#define PAGE 4096ULL
#define MAX_AREA (4ULL << 20)           /* Linux caps the receive area at 4 MiB */
#define ALIGN8(x) (((x) + 7) & ~7ULL)

/* ---- user ABI ---- */
#define IOC(dir, type, nr, size) (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | ((uint32_t)(type) << 8) | (uint32_t)(nr))
#define IO_(t, n) IOC(0, t, n, 0)
#define IOW_(t, n, s) IOC(1, t, n, s)
#define IOR_(t, n, s) IOC(2, t, n, s)
#define IOWR_(t, n, s) IOC(3, t, n, s)

struct binder_write_read { uint64_t write_size, write_consumed, write_buffer, read_size, read_consumed, read_buffer; };
struct binder_transaction_data {
    uint64_t target;                    /* u32 handle (commands) or binder pointer (BR_TRANSACTION) */
    uint64_t cookie;
    uint32_t code, flags;
    int32_t sender_pid; uint32_t sender_euid;
    uint64_t data_size, offsets_size;
    uint64_t buffer, offsets;
};
struct flat_binder_object { uint32_t type, flags; uint64_t binder; uint64_t cookie; };          /* binder or u32 handle */
struct binder_fd_object { uint32_t type, pad_flags; uint64_t fd; uint64_t cookie; };             /* u32 fd */
struct binder_buffer_object { uint32_t type, flags; uint64_t buffer, length, parent, parent_offset; };
struct binder_fd_array_object { uint32_t type, pad; uint64_t num_fds, parent, parent_offset; };
struct binder_node_debug_info { uint64_t ptr, cookie; uint32_t has_strong_ref, has_weak_ref; };
struct binder_node_info_for_ref { uint32_t handle, strong_count, weak_count, reserved1, reserved2, reserved3; };
struct binder_extended_error { uint32_t id, command; int32_t param; };
_Static_assert(sizeof(struct binder_transaction_data) == 64, "binder_transaction_data");
_Static_assert(sizeof(struct flat_binder_object) == 24 && sizeof(struct binder_fd_object) == 24, "binder objects");
_Static_assert(sizeof(struct binder_buffer_object) == 40 && sizeof(struct binder_fd_array_object) == 32, "binder sg objects");

#define PACK(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define TYPE_BINDER PACK('s', 'b', '*', 0x85)
#define TYPE_WEAK_BINDER PACK('w', 'b', '*', 0x85)
#define TYPE_HANDLE PACK('s', 'h', '*', 0x85)
#define TYPE_WEAK_HANDLE PACK('w', 'h', '*', 0x85)
#define TYPE_FD PACK('f', 'd', '*', 0x85)
#define TYPE_FDA PACK('f', 'd', 'a', 0x85)
#define TYPE_PTR PACK('p', 't', '*', 0x85)
#define FLAT_ACCEPTS_FDS 0x100U
#define FLAT_TXN_SECURITY_CTX 0x1000U
#define BUFFER_HAS_PARENT 1U
#define TF_ONE_WAY 0x01U
#define TF_ACCEPT_FDS 0x10U
#define TF_CLEAR_BUF 0x20U

#define BINDER_WRITE_READ IOWR_('b', 1, 48)
#define BINDER_SET_IDLE_TIMEOUT IOW_('b', 3, 8)
#define BINDER_SET_MAX_THREADS IOW_('b', 5, 4)
#define BINDER_SET_IDLE_PRIORITY IOW_('b', 6, 4)
#define BINDER_SET_CONTEXT_MGR IOW_('b', 7, 4)
#define BINDER_THREAD_EXIT IOW_('b', 8, 4)
#define BINDER_VERSION IOWR_('b', 9, 4)
#define BINDER_GET_NODE_DEBUG_INFO IOWR_('b', 11, 24)
#define BINDER_GET_NODE_INFO_FOR_REF IOWR_('b', 12, 24)
#define BINDER_SET_CONTEXT_MGR_EXT IOW_('b', 13, 24)
#define BINDER_FREEZE IOW_('b', 14, 12)
#define BINDER_GET_FROZEN_INFO IOWR_('b', 15, 12)
#define BINDER_ENABLE_ONEWAY_SPAM_DETECTION IOW_('b', 16, 4)
#define BINDER_GET_EXTENDED_ERROR IOWR_('b', 17, 12)
#define PROTOCOL_VERSION 8

#define BR_ERROR IOR_('r', 0, 4)
#define BR_OK IO_('r', 1)
#define BR_TRANSACTION IOR_('r', 2, 64)
#define BR_REPLY IOR_('r', 3, 64)
#define BR_DEAD_REPLY IO_('r', 5)
#define BR_TRANSACTION_COMPLETE IO_('r', 6)
#define BR_INCREFS IOR_('r', 7, 16)
#define BR_ACQUIRE IOR_('r', 8, 16)
#define BR_RELEASE IOR_('r', 9, 16)
#define BR_DECREFS IOR_('r', 10, 16)
#define BR_NOOP IO_('r', 12)
#define BR_SPAWN_LOOPER IO_('r', 13)
#define BR_DEAD_BINDER IOR_('r', 15, 8)
#define BR_CLEAR_DEATH_NOTIFICATION_DONE IOR_('r', 16, 8)
#define BR_FAILED_REPLY IO_('r', 17)

#define BC_TRANSACTION IOW_('c', 0, 64)
#define BC_REPLY IOW_('c', 1, 64)
#define BC_FREE_BUFFER IOW_('c', 3, 8)
#define BC_INCREFS IOW_('c', 4, 4)
#define BC_ACQUIRE IOW_('c', 5, 4)
#define BC_RELEASE IOW_('c', 6, 4)
#define BC_DECREFS IOW_('c', 7, 4)
#define BC_INCREFS_DONE IOW_('c', 8, 16)
#define BC_ACQUIRE_DONE IOW_('c', 9, 16)
#define BC_REGISTER_LOOPER IO_('c', 11)
#define BC_ENTER_LOOPER IO_('c', 12)
#define BC_EXIT_LOOPER IO_('c', 13)
#define BC_REQUEST_DEATH_NOTIFICATION IOW_('c', 14, 12)
#define BC_CLEAR_DEATH_NOTIFICATION IOW_('c', 15, 12)
#define BC_DEAD_BINDER_DONE IOW_('c', 16, 8)
#define BC_TRANSACTION_SG IOW_('c', 17, 72)
#define BC_REPLY_SG IOW_('c', 18, 72)

#define LOOPER_REGISTERED 1U
#define LOOPER_ENTERED 2U
#define LOOPER_EXITED 4U
#define LOOPER_INVALID 8U
#define LOOPER_WAITING 16U

/* ---- intrusive lists (a work item is queued when its entry is not self-linked) ---- */
struct blist { struct blist *prev, *next; };
#define CONTAINER(p, type, member) ((type*)((char*)(p) - __builtin_offsetof(type, member)))
static void blist_init(struct blist* l) { l->prev = l->next = l; }
static bool blist_empty(const struct blist* l) { return l->next == l; }
static void blist_add_tail(struct blist* head, struct blist* e) { e->prev = head->prev; e->next = head; head->prev->next = e; head->prev = e; }
static void blist_del(struct blist* e) { e->prev->next = e->next; e->next->prev = e->prev; e->prev = e->next = e; }
static struct blist* blist_pop(struct blist* l) { if (blist_empty(l)) return NULL; struct blist* e = l->next; blist_del(e); return e; }

enum { W_TRANSACTION = 1, W_TRANSACTION_COMPLETE, W_RETURN_ERROR, W_NODE, W_DEAD_BINDER, W_DEAD_BINDER_AND_CLEAR, W_CLEAR_DEATH };
struct work { struct blist entry; int type; };
static void work_init(struct work* w, int type) { blist_init(&w->entry); w->type = type; }
static bool work_queued(const struct work* w) { return !blist_empty(&w->entry); }
static void work_dequeue(struct work* w) { blist_del(&w->entry); }

/* `manager_uid`: the effective user of the first context manager (`claimed`), as Linux binder_context_mgr_uid. When that
 * one dies only a process of the same user takes its place, until nobody has the device open any more. */
struct context { const char* path; unsigned minor; struct node* manager; bool claimed; uint32_t manager_uid; };
static struct context contexts[] = {{.path = "/dev/binder", .minor = 60}, {.path = "/dev/hwbinder", .minor = 61}, {.path = "/dev/vndbinder", .minor = 62}};
#define CONTEXTS (sizeof(contexts) / sizeof(contexts[0]))
/* Who may become a context's manager (Linux: an SELinux rule and the first manager's uid). The contexts are the whole
 * machine's: root, and Android's system user (servicemanager) in the container that root started - not the desktop user,
 * who has the same number outside of it, and no app after servicemanager has died. */
static bool may_manage(void) {
    struct credentials* who = credentials_current();
    if (credentials_capable(who, NULL, 21)) return true;   /* CAP_SYS_ADMIN */
    return credentials_kernel_id(who, false, 1) == 1000 && !namespace_id(credentials_namespace(who)) && task_pid_namespace() != pid_namespace_root();
}

struct error_work { struct work work; uint32_t cmd; };
struct proc {
    struct blist link;                  /* procs */
    struct context* context;
    uint32_t pid, euid;                 /* opener: internal tgid and kernel euid (Linux proc->cred) */
    struct blist threads, nodes, refs, todo, delivered_death, buffers, waiting;
    uint32_t max_threads, requested_threads, started_threads;
    struct memory_file* memory;         /* the receive area; mapped read-only at user_base once mapped */
    uint64_t user_base, size, free_async;
    bool mapped;
};
struct thread {
    struct blist link, waiting;         /* proc->threads, proc->waiting (idle loopers) */
    struct proc* proc; uint32_t tid;
    unsigned looper; bool need_return, in_ioctl;
    struct blist todo;
    struct transaction* stack;
    struct error_work return_error, reply_error;
    struct binder_extended_error ee;
};
struct node {
    struct work work;                   /* reference-count news for the owner (BR_INCREFS ...) */
    struct blist link;                  /* owner's nodes, or dead_nodes */
    struct proc* proc;                  /* NULL once the owner died */
    uint64_t ptr, cookie;
    int internal_strong, local_strong, local_weak;
    struct blist refs;
    bool has_strong, pending_strong, has_weak, pending_weak, accept_fds, has_async;
    struct blist async_todo;
};
struct death { struct work work; uint64_t cookie; };
struct ref {
    struct blist link, node_link;       /* proc->refs (sorted by desc), node->refs */
    struct proc* proc; struct node* node;
    uint32_t desc; int strong, weak;
    struct death* death;
};
struct fixup { struct fixup* next; struct open_file* file; uint64_t offset; int fd; };
struct held { struct node* node; uint32_t desc; bool strong; };   /* one reference: the owner's own node, or its handle */
struct buffer {
    struct blist link;                  /* proc->buffers, sorted by offset */
    uint64_t offset, size, data_size, offsets_size;
    struct transaction* transaction; struct node* target_node;
    struct held* held; uint32_t holds, room;   /* what its objects refer to, until the buffer goes */
    bool allow_user_free, async, clear_on_free;
};
struct transaction {
    struct work work;
    struct thread* from; struct transaction* from_parent;
    struct proc* to_proc; struct thread* to_thread; struct transaction* to_parent;
    struct buffer* buffer;
    uint32_t code, flags, sender_pid, sender_euid;
    bool need_reply;
    struct fixup* fixups;
};

static struct blist procs = {&procs, &procs};
static struct blist dead_nodes = {&dead_nodes, &dead_nodes};
static uint32_t error_ids;
static unsigned notes;
static void say(const char* text) { if (notes < 32) { notes++; vga_print(text); } }   /* user errors (Linux binder_user_error), first 32 */
static const struct object_operations binder_operations;

/* ---- wake-ups: a thread sleeps on itself; pollers watch the proc ---- */
static void notify_pollers(struct proc* p) { event_source_changed(p, 1); }
static void enqueue_thread(struct thread* t, struct work* w) {
    blist_add_tail(&t->todo, &w->entry);
    task_wake_channel(t);
    if (!t->in_ioctl) notify_pollers(t->proc);
}
/* Work for any thread of the process: an idle looper gets it (Linux binder_select_thread), else the process queue. */
static void proc_work(struct proc* p, struct work* w) {
    if (!blist_empty(&p->waiting)) {
        struct thread* t = CONTAINER(p->waiting.next, struct thread, waiting);
        blist_del(&t->waiting); enqueue_thread(t, w); return;
    }
    blist_add_tail(&p->todo, &w->entry); notify_pollers(p);
}
static void thread_or_proc_work(struct thread* t, struct work* w) {
    if (t->looper & (LOOPER_REGISTERED | LOOPER_ENTERED)) enqueue_thread(t, w); else proc_work(t->proc, w);
}

/* ---- the receive area (kernel side of the read-only user mapping) ---- */
static bool area_write(struct proc* p, uint64_t offset, const void* source, uint64_t n) {
    const uint8_t* from = source;
    while (n) {
        uint64_t frame = memory_file_page(p->memory, offset / PAGE, true); if (!frame) return false;
        uint64_t in = offset % PAGE, chunk = PAGE - in < n ? PAGE - in : n;
        memcpy((uint8_t*)phys_to_virt(frame) + in, from, chunk);
        offset += chunk; from += chunk; n -= chunk;
    }
    return true;
}
static bool area_clear(struct proc* p, uint64_t offset, uint64_t n) {
    while (n) {
        uint64_t frame = memory_file_page(p->memory, offset / PAGE, true); if (!frame) return false;
        uint64_t in = offset % PAGE, chunk = PAGE - in < n ? PAGE - in : n;
        memset((uint8_t*)phys_to_virt(frame) + in, 0, chunk);
        offset += chunk; n -= chunk;
    }
    return true;
}

/* ---- staging: the caller's data in kernel pages before anything else is touched ---- */
struct stage { uint64_t size, count; uint64_t* pages; };
static void stage_free(struct stage* s) {
    if (!s->pages) return;
    for (uint64_t i = 0; i < s->count; i++) if (s->pages[i]) page_free(s->pages[i]);
    kfree(s->pages, s->count * sizeof(uint64_t)); s->pages = NULL;
}
static bool stage_alloc(struct stage* s, uint64_t size) {
    s->size = size; s->count = size ? (size + PAGE - 1) / PAGE : 1;
    s->pages = kalloc(s->count * sizeof(uint64_t)); if (!s->pages) return false;
    for (uint64_t i = 0; i < s->count; i++) {
        s->pages[i] = page_alloc(); if (!s->pages[i]) { stage_free(s); return false; }
        memset((void*)s->pages[i], 0, PAGE);
    }
    return true;
}
static bool stage_from_user(struct stage* s, uint64_t offset, uint64_t user, uint64_t n) {
    if (!n) return true;
    if (offset > s->size || n > s->size - offset || !accessible(user, n, false)) return false;
    while (n) {
        uint64_t in = offset % PAGE, chunk = PAGE - in < n ? PAGE - in : n;
        if (copy_from_user((uint8_t*)s->pages[offset / PAGE] + in, (const void*)user, chunk)) return false;
        offset += chunk; user += chunk; n -= chunk;
    }
    return true;
}
static void stage_read(const struct stage* s, uint64_t offset, void* target, uint64_t n) {
    uint8_t* to = target;
    while (n) {
        uint64_t in = offset % PAGE, chunk = PAGE - in < n ? PAGE - in : n;
        memcpy(to, (uint8_t*)s->pages[offset / PAGE] + in, chunk);
        offset += chunk; to += chunk; n -= chunk;
    }
}
static void stage_write(struct stage* s, uint64_t offset, const void* source, uint64_t n) {
    const uint8_t* from = source;
    while (n) {
        uint64_t in = offset % PAGE, chunk = PAGE - in < n ? PAGE - in : n;
        memcpy((uint8_t*)s->pages[offset / PAGE] + in, from, chunk);
        offset += chunk; from += chunk; n -= chunk;
    }
}
static bool stage_to_area(const struct stage* s, struct proc* p, uint64_t at) {
    for (uint64_t done = 0; done < s->size;) {
        uint64_t chunk = PAGE - done % PAGE; if (chunk > s->size - done) chunk = s->size - done;
        if (!area_write(p, at + done, (uint8_t*)s->pages[done / PAGE] + done % PAGE, chunk)) return false;
        done += chunk;
    }
    return true;
}

/* ---- buffers in a receive area (first fit, sorted by offset) ---- */
static struct buffer* buffer_alloc(struct proc* p, uint64_t data_size, uint64_t offsets_size, uint64_t extra_size, bool async, int* error) {
    if (!p->mapped) { *error = -3; return NULL; }            /* ESRCH: no area (Linux: no vma) */
    uint64_t size = ALIGN8(data_size) + ALIGN8(offsets_size) + ALIGN8(extra_size);
    if (size < 8) size = 8;
    if (async && size > p->free_async) { *error = -28; return NULL; }
    uint64_t at = 0; struct blist* pos;
    for (pos = p->buffers.next; pos != &p->buffers; pos = pos->next) {
        struct buffer* b = CONTAINER(pos, struct buffer, link);
        if (b->offset >= at && b->offset - at >= size) break;
        at = b->offset + b->size;
    }
    if (at > p->size || p->size - at < size) { *error = -28; return NULL; }
    struct buffer* b = kalloc(sizeof(*b)); if (!b) { *error = -12; return NULL; }
    b->offset = at; b->size = size; b->data_size = data_size; b->offsets_size = offsets_size; b->async = async;
    blist_add_tail(pos, &b->link);
    if (async) p->free_async -= size;
    return b;
}
static void buffer_free(struct proc* p, struct buffer* b) {
    if (b->clear_on_free) area_clear(p, b->offset, b->size);
    if (b->async) p->free_async += b->size;
    kfree(b->held, b->room * sizeof(struct held)); blist_del(&b->link); kfree(b, sizeof(*b));
}
static struct buffer* buffer_by_user(struct proc* p, uint64_t address) {
    for (struct blist* e = p->buffers.next; e != &p->buffers; e = e->next) {
        struct buffer* b = CONTAINER(e, struct buffer, link);
        if (p->user_base + b->offset == address) return b;
    }
    return NULL;
}

/* ---- nodes and refs (Linux binder_inc_node / binder_dec_node / binder_inc_ref ...) ---- */
static struct node* node_get(struct proc* p, uint64_t ptr) {
    for (struct blist* e = p->nodes.next; e != &p->nodes; e = e->next) { struct node* n = CONTAINER(e, struct node, link); if (n->ptr == ptr) return n; }
    return NULL;
}
static struct node* node_new(struct proc* p, uint64_t ptr, uint64_t cookie, uint32_t flags) {
    struct node* n = kalloc(sizeof(*n)); if (!n) return NULL;
    work_init(&n->work, W_NODE); blist_init(&n->refs); blist_init(&n->async_todo);
    n->proc = p; n->ptr = ptr; n->cookie = cookie; n->accept_fds = (flags & FLAT_ACCEPTS_FDS) != 0;
    blist_add_tail(&p->nodes, &n->link); return n;
}
static void node_free(struct node* n) { work_dequeue(&n->work); blist_del(&n->link); kfree(n, sizeof(*n)); }
/* A strong or weak reference: the owner hears of the first one (BR_ACQUIRE/BR_INCREFS). `via`: the sending thread of
 * the owner, which then learns it before it returns (Linux target_list). */
static void inc_node(struct node* n, bool strong, bool internal, struct thread* via) {
    if (strong) {
        if (internal) n->internal_strong++; else n->local_strong++;
        if (!n->has_strong && n->proc && via && via->proc == n->proc) { work_dequeue(&n->work); enqueue_thread(via, &n->work); }
    } else {
        if (!internal) n->local_weak++;
        if (!n->has_weak && n->proc && !work_queued(&n->work)) {
            if (via && via->proc == n->proc) enqueue_thread(via, &n->work); else proc_work(n->proc, &n->work);
        }
    }
}
/* Drops a reference; the node may be freed (callers must not use it afterwards). */
static void dec_node(struct node* n, bool strong, bool internal) {
    if (strong) {
        int* count = internal ? &n->internal_strong : &n->local_strong;
        if (*count <= 0) { say("[64] binder: strong node reference underflow\n"); return; }
        (*count)--;
        if (n->local_strong || n->internal_strong) return;
    } else {
        if (!internal) { if (n->local_weak <= 0) { say("[64] binder: weak node reference underflow\n"); return; } n->local_weak--; }
        if (n->local_weak || !blist_empty(&n->refs)) return;
    }
    if (n->proc && (n->has_strong || n->has_weak)) { if (!work_queued(&n->work)) proc_work(n->proc, &n->work); }
    else if (blist_empty(&n->refs) && !n->local_strong && !n->local_weak && !n->internal_strong) node_free(n);
}
static struct ref* ref_by_desc(struct proc* p, uint32_t desc) {
    for (struct blist* e = p->refs.next; e != &p->refs; e = e->next) {
        struct ref* r = CONTAINER(e, struct ref, link);
        if (r->desc == desc) return r;
        if (r->desc > desc) break;
    }
    return NULL;
}
static struct ref* ref_for_node(struct proc* p, struct node* n) {
    for (struct blist* e = n->refs.next; e != &n->refs; e = e->next) { struct ref* r = CONTAINER(e, struct ref, node_link); if (r->proc == p) return r; }
    struct ref* r = kalloc(sizeof(*r)); if (!r) return NULL;
    r->proc = p; r->node = n;
    uint32_t desc = n == p->context->manager ? 0 : 1; struct blist* pos;
    for (pos = p->refs.next; pos != &p->refs; pos = pos->next) {   /* the smallest free handle from there (refs are sorted) */
        struct ref* o = CONTAINER(pos, struct ref, link);
        if (o->desc < desc) continue;
        if (o->desc > desc) break;
        desc++;
    }
    r->desc = desc; blist_add_tail(pos, &r->link); blist_add_tail(&n->refs, &r->node_link);
    return r;
}
static void inc_ref(struct ref* r, bool strong, struct thread* via) {
    if (strong) { if (!r->strong) inc_node(r->node, true, true, via); r->strong++; }
    else { if (!r->weak) inc_node(r->node, false, true, via); r->weak++; }
}
static void ref_free(struct ref* r) {
    struct node* n = r->node;
    if (r->strong) dec_node(n, true, true);
    blist_del(&r->node_link); blist_del(&r->link);
    dec_node(n, false, true);
    if (r->death) { work_dequeue(&r->death->work); kfree(r->death, sizeof(struct death)); }
    kfree(r, sizeof(*r));
}
static bool dec_ref(struct ref* r, bool strong) {
    if (strong) { if (!r->strong) return false; if (!--r->strong) dec_node(r->node, true, true); }
    else { if (!r->weak) return false; r->weak--; }
    if (!r->strong && !r->weak) ref_free(r);
    return true;
}

/* ---- transactions ---- */
/* The files of a transaction, already taken off it: the last reference to one may sleep in its release. */
static void fixups_release(struct fixup* f) {
    for (struct fixup* next; f; f = next) { next = f->next; struct open_file* file = f->file; kfree(f, sizeof(*f)); fd_unpin(file); }
}
static void free_transaction(struct transaction* t) {
    if (t->buffer) t->buffer->transaction = NULL;
    work_dequeue(&t->work);
    struct fixup* fixups = t->fixups; kfree(t, sizeof(*t));
    fixups_release(fixups);
}
/* A synchronous call failed or its callee died: the waiting caller gets `error` (Linux binder_send_failed_reply). */
static void send_failed_reply(struct transaction* t, uint32_t error) {
    while (t) {
        struct thread* target = t->from;
        if (target) {
            if (target->stack == t) target->stack = t->from_parent;
            if (target->reply_error.cmd == BR_OK) { target->reply_error.cmd = error; enqueue_thread(target, &target->reply_error.work); }
            free_transaction(t); return;
        }
        struct transaction* next = t->from_parent;   /* the caller died too: the call it was serving fails as well */
        free_transaction(t); t = next;
    }
}
/* Drops the target node and what the buffer's objects hold in its owner (Linux binder_transaction_buffer_release), as
 * translate noted it. A node cannot go before its last note: each one is a count of its own. */
static void buffer_release(struct proc* p, struct buffer* b) {
    if (b->target_node) { struct node* n = b->target_node; b->target_node = NULL; dec_node(n, true, false); }
    for (uint32_t i = 0; i < b->holds; i++) {
        struct held* h = &b->held[i];
        if (h->node) { dec_node(h->node, h->strong, false); continue; }
        struct ref* r = ref_by_desc(p, h->desc); if (r) dec_ref(r, h->strong);
    }
    b->holds = 0;
}
/* BC_FREE_BUFFER and failure paths: the next one-way call of the node may run, the objects' references go. */
static void free_buffer(struct proc* p, struct buffer* b) {
    if (b->transaction) { b->transaction->buffer = NULL; b->transaction = NULL; }
    if (b->async && b->target_node && b->target_node->proc == p) {
        struct node* n = b->target_node; struct blist* next = blist_pop(&n->async_todo);
        if (!next) n->has_async = false; else proc_work(p, CONTAINER(next, struct work, entry));
    }
    buffer_release(p, b);
    buffer_free(p, b);
}
static void release_work(struct proc* p, struct blist* list, bool dying) {
    for (struct blist* e; (e = blist_pop(list));) {
        struct work* w = CONTAINER(e, struct work, entry);
        switch (w->type) {
        case W_TRANSACTION: {
            struct transaction* t = CONTAINER(w, struct transaction, work);
            if (!dying && t->buffer && t->to_proc == p) {   /* never delivered: its buffer goes back now */
                struct buffer* b = t->buffer; t->buffer = NULL; b->transaction = NULL; free_buffer(p, b);
            }
            if (t->need_reply) send_failed_reply(t, BR_DEAD_REPLY); else free_transaction(t);
            break;
        }
        case W_TRANSACTION_COMPLETE: kfree(w, sizeof(*w)); break;
        case W_NODE: case W_DEAD_BINDER: if (!dying) proc_work(p, w); break;   /* an exiting thread's: another thread's job */
        case W_DEAD_BINDER_AND_CLEAR: case W_CLEAR_DEATH: kfree(CONTAINER(w, struct death, work), sizeof(struct death)); break;
        default: break;   /* return errors are part of the thread */
        }
    }
}

static unsigned object_size(uint32_t type) {
    switch (type) {
    case TYPE_BINDER: case TYPE_WEAK_BINDER: case TYPE_HANDLE: case TYPE_WEAK_HANDLE: return sizeof(struct flat_binder_object);
    case TYPE_FD: return sizeof(struct binder_fd_object);
    case TYPE_FDA: return sizeof(struct binder_fd_array_object);
    case TYPE_PTR: return sizeof(struct binder_buffer_object);
    default: return 0;
    }
}
static bool add_fixup(struct transaction* t, uint32_t fd, uint64_t offset) {
    struct open_file* file = fd_lookup(fd); if (!file) return false;
    struct fixup* f = kalloc(sizeof(*f)); if (!f) return false;
    fd_pin(file); f->file = file; f->offset = offset; f->fd = -1;
    struct fixup** tail = &t->fixups; while (*tail) tail = &(*tail)->next;   /* in object order */
    *tail = f; return true;
}
static void buffer_hold(struct buffer* b, struct node* node, uint32_t desc, bool strong) { b->held[b->holds++] = (struct held){node, desc, strong}; }
/* The earlier scatter-gather object `index` of a staged transaction (translated already), for object `i`. */
static bool stage_parent(const struct stage* s, uint64_t offsets, uint64_t index, uint64_t i, struct binder_buffer_object* parent) {
    uint64_t at; uint32_t type; if (index >= i) return false;
    stage_read(s, offsets + index * 8, &at, 8); stage_read(s, at, &type, 4); if (type != TYPE_PTR) return false;
    stage_read(s, at, parent, sizeof(*parent)); return true;
}
/* Rewrites the objects of a staged transaction for the receiver (Linux binder_translate_*): 0 or -errno. It reads and
 * writes the kernel's copy, which has the layout of the buffer (data, offsets, scatter-gather bytes) and passed the
 * checks of transaction(): object offsets in rising order, types, sizes and the lengths of the scatter-gather buffers. */
static int translate(struct proc* p, struct thread* th, struct proc* tp, struct stage* s, struct buffer* b, struct transaction* t, bool fds_ok) {
    uint64_t count = b->offsets_size / 8, offsets = ALIGN8(b->data_size), sg = offsets + ALIGN8(b->offsets_size);
    uint64_t user = tp->user_base + b->offset;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t at; uint32_t type; stage_read(s, offsets + i * 8, &at, 8); stage_read(s, at, &type, 4);
        if (type == TYPE_BINDER || type == TYPE_WEAK_BINDER) {
            struct flat_binder_object o; stage_read(s, at, &o, sizeof(o));
            struct node* n = node_get(p, o.binder);
            if (!n && !(n = node_new(p, o.binder, o.cookie, o.flags))) return -12;
            if (n->cookie != o.cookie) return -22;
            struct ref* r = ref_for_node(tp, n); if (!r) return -12;
            inc_ref(r, type == TYPE_BINDER, th); buffer_hold(b, NULL, r->desc, type == TYPE_BINDER);
            o.type = type == TYPE_BINDER ? TYPE_HANDLE : TYPE_WEAK_HANDLE; o.binder = r->desc; o.cookie = 0;
            stage_write(s, at, &o, sizeof(o));
        } else if (type == TYPE_HANDLE || type == TYPE_WEAK_HANDLE) {
            struct flat_binder_object o; stage_read(s, at, &o, sizeof(o));
            struct ref* r = ref_by_desc(p, (uint32_t)o.binder);
            if (!r || (type == TYPE_HANDLE && !r->strong)) return -22;
            struct node* n = r->node;
            if (n->proc == tp) {   /* back to its owner: the object itself */
                o.type = type == TYPE_HANDLE ? TYPE_BINDER : TYPE_WEAK_BINDER; o.binder = n->ptr; o.cookie = n->cookie;
                inc_node(n, type == TYPE_HANDLE, false, NULL); buffer_hold(b, n, 0, type == TYPE_HANDLE);
            } else {
                struct ref* other = ref_for_node(tp, n); if (!other) return -12;
                inc_ref(other, type == TYPE_HANDLE, NULL); buffer_hold(b, NULL, other->desc, type == TYPE_HANDLE);
                o.binder = other->desc; o.cookie = 0;
            }
            stage_write(s, at, &o, sizeof(o));
        } else if (type == TYPE_FD) {
            struct binder_fd_object o; stage_read(s, at, &o, sizeof(o));
            if (!fds_ok) return -1;
            if (!add_fixup(t, (uint32_t)o.fd, at + 8)) return -9;
        } else if (type == TYPE_PTR) {
            struct binder_buffer_object o; stage_read(s, at, &o, sizeof(o));
            uint64_t copy = sg;   /* stage A put its bytes here, in object order */
            sg += ALIGN8(o.length);
            if (o.flags & BUFFER_HAS_PARENT) {   /* the parent's pointer to this buffer now points at the copy */
                struct binder_buffer_object parent;
                if (!stage_parent(s, offsets, o.parent, i, &parent) || o.parent_offset > parent.length || parent.length - o.parent_offset < 8 || (o.parent_offset & 3)) return -22;
                uint64_t pointer = user + copy; stage_write(s, parent.buffer - user + o.parent_offset, &pointer, 8);
            }
            o.buffer = user + copy;
            stage_write(s, at, &o, sizeof(o));
        } else {   /* TYPE_FDA: descriptors inside an earlier scatter-gather buffer */
            struct binder_fd_array_object o; stage_read(s, at, &o, sizeof(o));
            struct binder_buffer_object parent;
            if (!fds_ok) return -1;
            if (o.num_fds > 0x10000 || !stage_parent(s, offsets, o.parent, i, &parent) || (o.parent_offset & 3) || o.parent_offset > parent.length ||
                (parent.length - o.parent_offset) / 4 < o.num_fds) return -22;
            uint64_t array = parent.buffer - user + o.parent_offset;
            for (uint64_t k = 0; k < o.num_fds; k++) {
                uint32_t fd; stage_read(s, array + k * 4, &fd, 4);
                if (!add_fixup(t, fd, array + k * 4)) return -9;
            }
        }
    }
    return 0;
}
static void fail_thread(struct thread* th, uint32_t error, int param, uint32_t command) {
    th->ee.id = ++error_ids; th->ee.command = error; th->ee.param = param; (void)command;
    if (th->return_error.cmd == BR_OK) { th->return_error.cmd = error; enqueue_thread(th, &th->return_error.work); }
}
/* A call or reply. What goes wrong is reported to the threads as return commands (0); -14 only when no memory was free
 * for a page of the caller's data: nothing has happened yet, and the command runs again (kernel.c native_dispatch). */
static int transaction(struct proc* p, struct thread* th, const struct binder_transaction_data* tr, bool reply, uint64_t extra_size) {
    uint32_t error = BR_FAILED_REPLY, holds = 0; int param = -22;
    struct stage s = {0};
    uint64_t data_al = ALIGN8(tr->data_size), offsets_al = ALIGN8(tr->offsets_size), total;
    if ((tr->offsets_size & 7) || (extra_size & 7) || tr->data_size > MAX_AREA || tr->offsets_size > MAX_AREA || extra_size > MAX_AREA) goto fail;
    total = data_al + offsets_al + extra_size;
    if (total > MAX_AREA) goto fail;
    /* Stage A: the caller's bytes, offsets and scatter-gather buffers into kernel pages, and all checks of their form. */
    param = -12; if (!stage_alloc(&s, total)) goto fail;
    if (!stage_from_user(&s, 0, tr->buffer, tr->data_size) || !stage_from_user(&s, data_al, tr->offsets, tr->offsets_size)) goto fault;
    param = -22;
    for (uint64_t i = 0, sg = data_al + offsets_al, end_of_last = 0; i < tr->offsets_size / 8; i++) {
        uint64_t at; uint32_t type; stage_read(&s, data_al + i * 8, &at, 8);
        if ((at & 3) || at < end_of_last || at > tr->data_size || tr->data_size - at < 4) goto fail;
        stage_read(&s, at, &type, 4);
        unsigned size = object_size(type); if (!size || tr->data_size - at < size) goto fail;
        end_of_last = at + size;
        if (size == sizeof(struct flat_binder_object) && type != TYPE_FD) holds++;
        if (type != TYPE_PTR) continue;
        struct binder_buffer_object o; stage_read(&s, at, &o, sizeof(o));
        if (o.length > total - sg || ALIGN8(o.length) > total - sg) goto fail;
        if (!stage_from_user(&s, sg, o.buffer, o.length)) goto fault;
        sg += ALIGN8(o.length);
    }
    /* Stage B (no sleep from here on): the target, its buffer, the objects, the queues. */
    struct transaction* in_reply_to = NULL; struct thread* target_thread = NULL; struct proc* tp = NULL; struct node* target_node = NULL;
    param = -22;
    if (reply) {
        in_reply_to = th->stack;
        if (!in_reply_to || in_reply_to->to_thread != th) goto fail;
        th->stack = in_reply_to->to_parent;
        target_thread = in_reply_to->from;
        if (!target_thread) { error = BR_DEAD_REPLY; goto fail_reply; }
        if (target_thread->stack != in_reply_to) goto fail_reply;
        tp = target_thread->proc;
    } else {
        if ((uint32_t)tr->target) {
            struct ref* r = ref_by_desc(p, (uint32_t)tr->target); if (!r) goto fail;
            target_node = r->node;
        } else {
            target_node = p->context->manager;
            if (target_node && target_node->proc == p) goto fail;   /* the context manager calling itself */
        }
        if (!target_node || !target_node->proc) { error = BR_DEAD_REPLY; param = -32; goto fail; }
        tp = target_node->proc;
        if (!(tr->flags & TF_ONE_WAY) && th->stack) {   /* a call back into a process up the call chain goes to its waiting thread */
            struct transaction* walk = th->stack;
            if (walk->to_thread != th) goto fail;
            for (; walk; walk = walk->from_parent) if (walk->from && walk->from->proc == tp) { target_thread = walk->from; break; }
        }
    }
    bool oneway = !reply && (tr->flags & TF_ONE_WAY), fds_ok = reply ? (in_reply_to->flags & TF_ACCEPT_FDS) != 0 : target_node->accept_fds;
    struct transaction* t = kalloc(sizeof(*t));
    struct work* complete = kalloc(sizeof(*complete));
    if (!t || !complete) { if (t) kfree(t, sizeof(*t)); if (complete) kfree(complete, sizeof(*complete)); param = -12; if (reply) goto fail_reply; goto fail; }
    work_init(&t->work, W_TRANSACTION); work_init(complete, W_TRANSACTION_COMPLETE);
    if (!reply && !oneway) t->from = th;
    t->sender_pid = p->pid; t->sender_euid = p->euid; t->to_proc = tp; t->to_thread = target_thread;
    t->code = tr->code; t->flags = tr->flags;
    int alloc_error = 0;
    struct buffer* b = buffer_alloc(tp, tr->data_size, tr->offsets_size, extra_size, oneway, &alloc_error);
    if (!b) {
        kfree(t, sizeof(*t)); kfree(complete, sizeof(*complete));
        error = alloc_error == -3 ? BR_DEAD_REPLY : BR_FAILED_REPLY; param = alloc_error;
        if (reply) goto fail_reply; goto fail;
    }
    b->transaction = t; t->buffer = b; b->clear_on_free = (tr->flags & TF_CLEAR_BUF) != 0;
    if (target_node) { b->target_node = target_node; inc_node(target_node, true, false, NULL); }
    param = -12;
    if (holds && !(b->held = kalloc(holds * sizeof(struct held)))) goto fail_buffer;
    b->room = holds;
    param = translate(p, th, tp, &s, b, t, fds_ok); if (param) goto fail_buffer;
    param = -12;
    if (!stage_to_area(&s, tp, b->offset) || !area_clear(tp, b->offset + s.size, b->size - s.size)) goto fail_buffer;
    stage_free(&s);
    if (reply) {
        enqueue_thread(th, complete);
        target_thread->stack = in_reply_to->from_parent;
        enqueue_thread(target_thread, &t->work);
        free_transaction(in_reply_to);
    } else if (!oneway) {
        t->need_reply = true; t->from_parent = th->stack; th->stack = t;
        enqueue_thread(th, complete);
        if (target_thread) enqueue_thread(target_thread, &t->work); else proc_work(tp, &t->work);
    } else {
        enqueue_thread(th, complete);
        if (target_node->has_async) blist_add_tail(&target_node->async_todo, &t->work.entry);   /* one at a time per node */
        else { target_node->has_async = true; proc_work(tp, &t->work); }
    }
    return 0;
fail_buffer:
    b->transaction = NULL; t->buffer = NULL; buffer_release(tp, b); buffer_free(tp, b);
    kfree(complete, sizeof(*complete)); free_transaction(t);
    if (reply) goto fail_reply;
    goto fail;
fault:
    if (task_starved()) { stage_free(&s); return -14; }
    param = -14;
fail:
    stage_free(&s);
    fail_thread(th, error, param, reply ? BC_REPLY : BC_TRANSACTION);
    return 0;
fail_reply:
    stage_free(&s);
    th->ee.id = ++error_ids; th->ee.command = error; th->ee.param = param;
    if (th->return_error.cmd == BR_OK) { th->return_error.cmd = BR_TRANSACTION_COMPLETE; enqueue_thread(th, &th->return_error.work); }
    send_failed_reply(in_reply_to, error);
    return 0;
}

/* ---- threads and processes ---- */
static struct thread* get_thread(struct proc* p) {
    uint32_t tid = task_tid();
    for (struct blist* e = p->threads.next; e != &p->threads; e = e->next) { struct thread* t = CONTAINER(e, struct thread, link); if (t->tid == tid) return t; }
    struct thread* t = kalloc(sizeof(*t)); if (!t) return NULL;
    t->proc = p; t->tid = tid; t->need_return = true;
    blist_init(&t->todo); blist_init(&t->waiting);
    work_init(&t->return_error.work, W_RETURN_ERROR); t->return_error.cmd = BR_OK;
    work_init(&t->reply_error.work, W_RETURN_ERROR); t->reply_error.cmd = BR_OK;
    t->ee.command = BR_OK;
    blist_add_tail(&p->threads, &t->link); return t;
}
/* BINDER_THREAD_EXIT and process teardown (Linux binder_thread_release). */
static void thread_release(struct proc* p, struct thread* th, bool dying) {
    struct transaction* t = th->stack, *send_reply = t && t->to_thread == th ? t : NULL;
    while (t) {
        if (t->to_thread == th) {
            t->to_proc = NULL; t->to_thread = NULL;
            if (t->buffer) { t->buffer->transaction = NULL; t->buffer = NULL; }
            t = t->to_parent;
        } else if (t->from == th) { t->from = NULL; t = t->from_parent; }
        else break;
    }
    th->stack = NULL;
    blist_del(&th->link); blist_del(&th->waiting);
    if (send_reply) send_failed_reply(send_reply, BR_DEAD_REPLY);
    release_work(p, &th->todo, dying);
    kfree(th, sizeof(*th));
}
static void node_release(struct node* n) {
    release_work(n->proc, &n->async_todo, true);
    work_dequeue(&n->work); blist_del(&n->link);
    if (blist_empty(&n->refs)) { kfree(n, sizeof(*n)); return; }
    n->proc = NULL; n->local_strong = n->local_weak = 0;
    blist_add_tail(&dead_nodes, &n->link);
    for (struct blist* e = n->refs.next; e != &n->refs; e = e->next) {
        struct ref* r = CONTAINER(e, struct ref, node_link);
        if (r->death && !work_queued(&r->death->work)) { r->death->work.type = W_DEAD_BINDER; proc_work(r->proc, &r->death->work); }
    }
}
static void binder_release(void* object) {
    struct proc* p = object;
    if (p->context->manager && p->context->manager->proc == p) p->context->manager = NULL;
    while (!blist_empty(&p->threads)) thread_release(p, CONTAINER(p->threads.next, struct thread, link), true);
    while (!blist_empty(&p->nodes)) node_release(CONTAINER(p->nodes.next, struct node, link));
    while (!blist_empty(&p->refs)) ref_free(CONTAINER(p->refs.next, struct ref, link));
    release_work(p, &p->todo, true);
    release_work(p, &p->delivered_death, true);
    while (!blist_empty(&p->buffers)) {
        struct buffer* b = CONTAINER(p->buffers.next, struct buffer, link);
        if (b->transaction) { b->transaction->buffer = NULL; b->transaction = NULL; }
        b->clear_on_free = false; buffer_free(p, b);
    }
    struct context* context = p->context; struct memory_file* memory = p->memory;
    blist_del(&p->link); kfree(p, sizeof(*p));
    bool open = false; for (struct blist* e = procs.next; e != &procs && !open; e = e->next) open = CONTAINER(e, struct proc, link)->context == context;
    if (!open) context->claimed = false;
    if (memory) memory_file_release(memory);
}

/* ---- BINDER_WRITE_READ ---- */
static int put32(uint64_t* at, uint64_t end, uint32_t value) {
    if (end - *at < 4) return -22;
    if (!accessible(*at, 4, true) || uput32(*at, value)) return -14;
    *at += 4; return 0;
}
static int put_bytes(uint64_t* at, uint64_t end, const void* data, uint64_t n) {
    if (end - *at < n) return -22;
    if (!accessible(*at, n, true) || copy_to_user((void*)*at, data, n)) return -14;
    *at += n; return 0;
}
static int thread_write(struct proc* p, struct thread* th, uint64_t buffer, uint64_t size, uint64_t* consumed) {
    if (*consumed > size) return -22;
    uint64_t at = buffer + *consumed, end = buffer + size;
    while (at < end && th->return_error.cmd == BR_OK) {
        uint32_t cmd; uint8_t payload[72];
        if (end - at < 4 || !accessible(at, 4, false) || copy_from_user(&cmd, (const void*)at, 4)) return -14;
        uint32_t need = (cmd >> 16) & 0x3FFF;
        if (need > sizeof(payload)) return -22;
        if (need && (end - at - 4 < need || !accessible(at + 4, need, false) || copy_from_user(payload, (const void*)(at + 4), need))) return -14;
        at += 4 + need;
        switch (cmd) {
        case BC_INCREFS: case BC_ACQUIRE: case BC_RELEASE: case BC_DECREFS: {
            uint32_t desc; memcpy(&desc, payload, 4);
            bool strong = cmd == BC_ACQUIRE || cmd == BC_RELEASE, increment = cmd == BC_INCREFS || cmd == BC_ACQUIRE;
            struct node* manager = p->context->manager;
            if (increment && !desc && manager) {   /* handle 0: a reference to the context manager, made on demand */
                if (manager->proc == p) { say("[64] binder: context manager acquiring handle 0\n"); return -22; }
                struct ref* r = ref_for_node(p, manager); if (!r) return -12;
                inc_ref(r, strong, NULL); break;
            }
            struct ref* r = ref_by_desc(p, desc);
            if (!r) { say("[64] binder: refcount change on an invalid handle\n"); break; }
            if (strong && !r->strong) { say("[64] binder: weak handle used as strong\n"); break; }   /* Linux need_strong_ref */
            if (increment) inc_ref(r, strong, NULL); else dec_ref(r, strong);
            break;
        }
        case BC_INCREFS_DONE: case BC_ACQUIRE_DONE: {
            uint64_t ptr, cookie; memcpy(&ptr, payload, 8); memcpy(&cookie, payload + 8, 8);
            struct node* n = node_get(p, ptr); bool strong = cmd == BC_ACQUIRE_DONE;
            if (!n || n->cookie != cookie) { say("[64] binder: refcount ack for an unknown node\n"); break; }
            bool* pending = strong ? &n->pending_strong : &n->pending_weak;
            if (!*pending) { say("[64] binder: refcount ack without a pending request\n"); break; }
            *pending = false; dec_node(n, strong, false);
            break;
        }
        case BC_FREE_BUFFER: {
            uint64_t address; memcpy(&address, payload, 8);
            struct buffer* b = buffer_by_user(p, address);
            if (!b || !b->allow_user_free) { say("[64] binder: BC_FREE_BUFFER of an unknown buffer\n"); break; }
            b->allow_user_free = false; free_buffer(p, b);
            break;
        }
        case BC_TRANSACTION: case BC_REPLY: case BC_TRANSACTION_SG: case BC_REPLY_SG: {
            struct binder_transaction_data tr; uint64_t extra = 0;
            memcpy(&tr, payload, sizeof(tr));
            if (cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG) memcpy(&extra, payload + 64, 8);
            int error = transaction(p, th, &tr, cmd == BC_REPLY || cmd == BC_REPLY_SG, extra); if (error) return error;
            break;
        }
        case BC_REGISTER_LOOPER:
            if (th->looper & LOOPER_ENTERED) th->looper |= LOOPER_INVALID;
            else if (!p->requested_threads) th->looper |= LOOPER_INVALID;
            else { p->requested_threads--; p->started_threads++; }
            th->looper |= LOOPER_REGISTERED; break;
        case BC_ENTER_LOOPER:
            if (th->looper & LOOPER_REGISTERED) th->looper |= LOOPER_INVALID;
            th->looper |= LOOPER_ENTERED; break;
        case BC_EXIT_LOOPER: th->looper |= LOOPER_EXITED; break;
        case BC_REQUEST_DEATH_NOTIFICATION: case BC_CLEAR_DEATH_NOTIFICATION: {
            uint32_t desc; uint64_t cookie; memcpy(&desc, payload, 4); memcpy(&cookie, payload + 4, 8);
            struct ref* r = ref_by_desc(p, desc);
            if (!r) { say("[64] binder: death notification for an invalid handle\n"); break; }
            if (cmd == BC_REQUEST_DEATH_NOTIFICATION) {
                if (r->death) { say("[64] binder: death notification already set\n"); break; }
                struct death* d = kalloc(sizeof(*d)); if (!d) return -12;
                work_init(&d->work, W_DEAD_BINDER); d->cookie = cookie; r->death = d;
                if (!r->node->proc) thread_or_proc_work(th, &d->work);   /* already dead */
            } else {
                struct death* d = r->death;
                if (!d || d->cookie != cookie) { say("[64] binder: clear of an unknown death notification\n"); break; }
                r->death = NULL;
                if (!work_queued(&d->work)) { d->work.type = W_CLEAR_DEATH; thread_or_proc_work(th, &d->work); }
                else if (d->work.type == W_DEAD_BINDER) d->work.type = W_DEAD_BINDER_AND_CLEAR;
            }
            break;
        }
        case BC_DEAD_BINDER_DONE: {
            uint64_t cookie; memcpy(&cookie, payload, 8);
            struct death* found = NULL;
            for (struct blist* e = p->delivered_death.next; e != &p->delivered_death; e = e->next) {
                struct death* d = CONTAINER(e, struct death, work.entry);
                if (d->cookie == cookie) { found = d; break; }
            }
            if (!found) { say("[64] binder: BC_DEAD_BINDER_DONE for an unknown cookie\n"); break; }
            work_dequeue(&found->work);
            if (found->work.type == W_DEAD_BINDER_AND_CLEAR) { found->work.type = W_CLEAR_DEATH; thread_or_proc_work(th, &found->work); }
            break;
        }
        default: return -22;   /* BC_ATTEMPT_ACQUIRE, BC_ACQUIRE_RESULT and unknown commands (Linux EINVAL) */
        }
        *consumed = at - buffer;
    }
    return 0;
}
static bool has_work(struct thread* th, bool proc_work_ok) {
    return !blist_empty(&th->todo) || th->need_return || (proc_work_ok && !blist_empty(&th->proc->todo));
}
static int wait_for_work(struct thread* th, bool proc_work_ok) {
    for (;;) {
        if (has_work(th, proc_work_ok)) return 0;
        if (proc_work_ok) blist_add_tail(&th->proc->waiting, &th->waiting);
        int error = task_wait_channel(th);
        blist_del(&th->waiting);
        if (error) return error;
    }
}
/* Installs a transaction's descriptors in the receiver (current) and patches their numbers into its buffer. */
static int apply_fixups(struct proc* p, struct transaction* t) {
    for (struct fixup* f = t->fixups; f; f = f->next) {
        int fd = fd_install(f->file, 0, true);
        if (fd < 0) {
            for (struct fixup* g = t->fixups; g != f; g = g->next) fd_close((uint64_t)g->fd);
            return fd;
        }
        f->fd = fd; uint32_t value = (uint32_t)fd;
        area_write(p, t->buffer->offset + f->offset, &value, 4);
    }
    struct fixup* done = t->fixups; t->fixups = NULL; fixups_release(done);
    return 0;
}
/* One work item for user space: 0 go on, 1 stop reading, <0 error. */
static int deliver(struct proc* p, struct thread* th, struct work* w, uint64_t* at, uint64_t end) {
    switch (w->type) {
    case W_RETURN_ERROR: {
        struct error_work* e = CONTAINER(w, struct error_work, work); uint32_t cmd = e->cmd; e->cmd = BR_OK;
        return put32(at, end, cmd);
    }
    case W_TRANSACTION_COMPLETE: kfree(w, sizeof(*w)); return put32(at, end, BR_TRANSACTION_COMPLETE);
    case W_NODE: {
        struct node* n = CONTAINER(w, struct node, work);
        uint64_t pc[2] = {n->ptr, n->cookie};
        bool strong = n->internal_strong || n->local_strong;
        bool weak = strong || !blist_empty(&n->refs) || n->local_weak;
        bool had_strong = n->has_strong, had_weak = n->has_weak;
        if (weak && !had_weak) { n->has_weak = n->pending_weak = true; n->local_weak++; }
        if (strong && !had_strong) { n->has_strong = n->pending_strong = true; n->local_strong++; }
        if (!strong && had_strong) n->has_strong = false;
        if (!weak && had_weak) n->has_weak = false;
        if (!weak && !strong) node_free(n);
        int error = 0;
        if (!error && weak && !had_weak && !(error = put32(at, end, BR_INCREFS))) error = put_bytes(at, end, pc, 16);
        if (!error && strong && !had_strong && !(error = put32(at, end, BR_ACQUIRE))) error = put_bytes(at, end, pc, 16);
        if (!error && !strong && had_strong && !(error = put32(at, end, BR_RELEASE))) error = put_bytes(at, end, pc, 16);
        if (!error && !weak && had_weak && !(error = put32(at, end, BR_DECREFS))) error = put_bytes(at, end, pc, 16);
        return error;
    }
    case W_DEAD_BINDER: case W_DEAD_BINDER_AND_CLEAR: case W_CLEAR_DEATH: {
        struct death* d = CONTAINER(w, struct death, work); uint64_t cookie = d->cookie;
        bool clear = w->type == W_CLEAR_DEATH;
        if (clear) kfree(d, sizeof(*d)); else blist_add_tail(&p->delivered_death, &d->work.entry);   /* until BC_DEAD_BINDER_DONE */
        int error = put32(at, end, clear ? BR_CLEAR_DEATH_NOTIFICATION_DONE : BR_DEAD_BINDER);
        if (!error) error = put_bytes(at, end, &cookie, 8);
        return error ? error : clear ? 0 : 1;   /* a death notice may start transactions: return to user space */
    }
    case W_TRANSACTION: break;
    default: return 0;
    }
    struct transaction* t = CONTAINER(w, struct transaction, work);
    struct buffer* b = t->buffer;
    if (!b) { free_transaction(t); return 0; }
    struct binder_transaction_data tr; memset(&tr, 0, sizeof(tr));
    uint32_t cmd = b->target_node ? BR_TRANSACTION : BR_REPLY;
    if (b->target_node) { tr.target = b->target_node->ptr; tr.cookie = b->target_node->cookie; }
    tr.code = t->code; tr.flags = t->flags;
    tr.sender_euid = credentials_visible_id(t->sender_euid, false);
    tr.sender_pid = t->from ? (int32_t)task_visible_pid(t->sender_pid) : 0;
    if (apply_fixups(p, t) < 0) {   /* no room for the descriptors: the call fails (Linux: fd fixups failed) */
        t->buffer = NULL; b->transaction = NULL; free_buffer(p, b);
        if (t->need_reply) send_failed_reply(t, BR_FAILED_REPLY); else free_transaction(t);
        if (cmd == BR_REPLY) { int error = put32(at, end, BR_FAILED_REPLY); return error ? error : 1; }
        return 0;
    }
    tr.data_size = b->data_size; tr.offsets_size = b->offsets_size;
    tr.buffer = p->user_base + b->offset; tr.offsets = tr.buffer + ALIGN8(b->data_size);
    b->allow_user_free = true;
    if (cmd == BR_TRANSACTION && !(t->flags & TF_ONE_WAY)) { t->to_parent = th->stack; t->to_thread = th; th->stack = t; }
    else free_transaction(t);
    int error = put32(at, end, cmd);
    if (!error) error = put_bytes(at, end, &tr, sizeof(tr));
    return error ? error : 1;
}
static int thread_read(struct proc* p, struct thread* th, uint64_t buffer, uint64_t size, uint64_t* consumed, bool nonblock) {
    if (*consumed > size) return -22;
    uint64_t at = buffer + *consumed, end = buffer + size;
    bool initial = *consumed == 0, delivered = false;
    if (initial) { int error = put32(&at, end, BR_NOOP); if (error) return error; }
    for (;;) {
        bool proc_work_ok = !th->stack && blist_empty(&th->todo) && (th->looper & (LOOPER_REGISTERED | LOOPER_ENTERED));
        th->looper |= LOOPER_WAITING;
        int error = nonblock ? (has_work(th, proc_work_ok) ? 0 : -11) : wait_for_work(th, proc_work_ok);
        th->looper &= ~LOOPER_WAITING;
        if (error) { *consumed = at - buffer; return error; }
        bool retry = false;
        for (;;) {
            struct blist* list;
            if (!blist_empty(&th->todo)) list = &th->todo;
            else if (proc_work_ok && !blist_empty(&p->todo)) list = &p->todo;
            else { retry = at - buffer == 4 && initial && !th->need_return; break; }
            if (end - at < 72 + 4) break;
            /* Room for any one item before it leaves its queue: a page that cannot be had must not lose a transaction or a
             * change of a reference count. What was delivered before counts; the rest waits for the next read. */
            if (!accessible(at, 72 + 4, true)) {
                if (delivered) break;
                *consumed = at - buffer; return -14;
            }
            int result = deliver(p, th, CONTAINER(blist_pop(list), struct work, entry), &at, end);
            if (result < 0) { *consumed = at - buffer; return result; }
            delivered = true;
            if (result > 0) break;
        }
        if (!retry) break;
    }
    *consumed = at - buffer;
    if (initial && !p->requested_threads && blist_empty(&p->waiting) && p->started_threads < p->max_threads &&
        (th->looper & (LOOPER_REGISTERED | LOOPER_ENTERED)) && accessible(buffer, 4, true) && !uput32(buffer, BR_SPAWN_LOOPER))
        p->requested_threads++;   /* it replaced the leading BR_NOOP */
    return 0;
}

/* ---- the descriptor ---- */
/* The counters of BINDER_WRITE_READ say which commands have run and what has been delivered. Storing them must not fail for want of
 * a free page: native_dispatch runs a call that did again, from the old counters. So this waits for the page itself. */
static bool counters_store(uint64_t address, const struct binder_write_read* bwr) {
    uint64_t starved = task_starved(); task_set_starved(0);   /* a page the read or write itself is to run again for */
    while (!accessible(address, sizeof(*bwr), true)) {
        if (!task_starved()) return false;
        task_set_starved(0); if (!user_touch(address, sizeof(*bwr), true)) return false;
    }
    task_set_starved(starved); return !copy_to_user((void*)address, bwr, sizeof(*bwr));
}
static int binder_ioctl(void* object, uint64_t command, uint64_t argument, uint64_t flags) {
    struct proc* p = object;
    struct thread* th = get_thread(p); if (!th) return -12;
    th->in_ioctl = true;
    int result = 0;
    switch (command) {
    case BINDER_WRITE_READ: {
        struct binder_write_read bwr;
        if (!accessible(argument, sizeof(bwr), true) || copy_from_user(&bwr, (const void*)argument, sizeof(bwr))) { result = -14; break; }
        if (bwr.write_size) result = thread_write(p, th, bwr.write_buffer, bwr.write_size, &bwr.write_consumed);
        if (!result && bwr.write_size && bwr.read_size && !counters_store(argument, &bwr)) result = -14;   /* the read may wait for long */
        if (!result && bwr.read_size) result = thread_read(p, th, bwr.read_buffer, bwr.read_size, &bwr.read_consumed, (flags & 0x800) != 0);
        else if (result) bwr.read_consumed = 0;
        if (!counters_store(argument, &bwr)) result = -14;
        break;
    }
    case BINDER_SET_MAX_THREADS: {
        uint32_t max; if (!accessible(argument, 4, false) || copy_from_user(&max, (const void*)argument, 4)) { result = -14; break; }
        p->max_threads = max; break;
    }
    case BINDER_SET_CONTEXT_MGR: case BINDER_SET_CONTEXT_MGR_EXT: {
        struct flat_binder_object o; memset(&o, 0, sizeof(o));
        if (command == BINDER_SET_CONTEXT_MGR_EXT && (!accessible(argument, sizeof(o), false) || copy_from_user(&o, (const void*)argument, sizeof(o)))) { result = -14; break; }
        if (!may_manage()) { result = -1; break; }
        if (p->context->manager) { result = -16; break; }
        uint32_t euid = credentials_kernel_id(credentials_current(), false, 1);
        if (p->context->claimed && p->context->manager_uid != euid) { result = -1; break; }
        struct node* n = node_get(p, o.binder);   /* one node per object, also when it was sent to somebody before */
        if (!n && !(n = node_new(p, o.binder, o.cookie, o.flags))) { result = -12; break; }
        n->local_weak++; n->local_strong++; n->has_strong = n->has_weak = true;
        p->context->manager = n; p->context->claimed = true; p->context->manager_uid = euid; break;
    }
    case BINDER_THREAD_EXIT: thread_release(p, th, false); return 0;
    case BINDER_VERSION: {
        if (!accessible(argument, 4, true) || uput32(argument, PROTOCOL_VERSION)) result = -14;
        break;
    }
    case BINDER_GET_NODE_INFO_FOR_REF: {
        struct binder_node_info_for_ref info;
        if (!accessible(argument, sizeof(info), true) || copy_from_user(&info, (const void*)argument, sizeof(info))) { result = -14; break; }
        if (info.strong_count || info.weak_count || info.reserved1 || info.reserved2 || info.reserved3) { result = -22; break; }
        if (!p->context->manager || p->context->manager->proc != p) { result = -1; break; }
        struct ref* r = ref_by_desc(p, info.handle);
        if (!r || !r->strong) { result = -22; break; }
        info.strong_count = (uint32_t)(r->node->local_strong + r->node->internal_strong); info.weak_count = (uint32_t)r->node->local_weak;
        if (copy_to_user((void*)argument, &info, sizeof(info))) result = -14;
        break;
    }
    case BINDER_GET_NODE_DEBUG_INFO: {
        struct binder_node_debug_info info;
        if (!accessible(argument, sizeof(info), true) || copy_from_user(&info, (const void*)argument, sizeof(info))) { result = -14; break; }
        uint64_t after = info.ptr; struct node* best = NULL;
        for (struct blist* e = p->nodes.next; e != &p->nodes; e = e->next) {
            struct node* n = CONTAINER(e, struct node, link);
            if (n->ptr > after && (!best || n->ptr < best->ptr)) best = n;
        }
        memset(&info, 0, sizeof(info));
        if (best) { info.ptr = best->ptr; info.cookie = best->cookie; info.has_strong_ref = best->has_strong; info.has_weak_ref = best->has_weak; }
        if (copy_to_user((void*)argument, &info, sizeof(info))) result = -14;
        break;
    }
    case BINDER_GET_EXTENDED_ERROR: {
        if (!accessible(argument, sizeof(th->ee), true) || copy_to_user((void*)argument, &th->ee, sizeof(th->ee))) { result = -14; break; }
        th->ee.id = 0; th->ee.command = BR_OK; th->ee.param = 0; break;
    }
    case BINDER_ENABLE_ONEWAY_SPAM_DETECTION: break;
    default: result = -22;   /* BINDER_FREEZE, BINDER_GET_FROZEN_INFO, idle timeout/priority, unknown */
    }
    th->in_ioctl = false; th->need_return = false;
    if (!blist_empty(&th->todo)) notify_pollers(p);   /* left for a later read (a polling looper) */
    return result;
}
static int64_t binder_io(void* object, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, uint64_t flags) {
    (void)object; (void)vectors; (void)count; (void)total; (void)write; (void)flags; return -22;
}
static uint32_t binder_ready(void* object) {   /* work for any thread that is not inside the driver (Linux binder_poll) */
    struct proc* p = object;
    if (!blist_empty(&p->todo)) return 1;
    for (struct blist* e = p->threads.next; e != &p->threads; e = e->next) {
        struct thread* t = CONTAINER(e, struct thread, link);
        if (!t->in_ioctl && !blist_empty(&t->todo)) return 1;
    }
    return 0;
}
static void* binder_source(void* object) { return object; }
static void binder_stat(void* object, struct linux_stat* stat) {
    struct proc* p = object;
    memset(stat, 0, sizeof(*stat)); stat->dev = 9; stat->ino = 0x42494e00 + p->context->minor; stat->nlink = 1;
    stat->mode = 0020666; stat->rdev = (10U << 8) | p->context->minor; stat->block_size = 4096;
}
static const struct object_operations binder_operations = {binder_io, binder_ioctl, binder_ready, binder_source, binder_release, binder_stat};

int binder_lookup(const char* path) {
    for (unsigned i = 0; i < CONTEXTS; i++) if (!strcmp(path, contexts[i].path)) return (int)contexts[i].minor;
    return -1;
}
int binder_open(const char* path, uint64_t flags) {
    struct context* context = NULL;
    for (unsigned i = 0; i < CONTEXTS; i++) if (!strcmp(path, contexts[i].path)) context = &contexts[i];
    if (!context) return -2;
    struct proc* p = kalloc(sizeof(*p)); if (!p) return -12;
    p->context = context; p->pid = task_pid(); p->euid = credentials_kernel_id(credentials_current(), false, 1);
    blist_init(&p->threads); blist_init(&p->nodes); blist_init(&p->refs); blist_init(&p->todo);
    blist_init(&p->delivered_death); blist_init(&p->buffers); blist_init(&p->waiting);
    int fd = fd_create_object(&binder_operations, p, (flags & (0x800 | 0x80000)) | 2, context->path);
    if (fd < 0) { kfree(p, sizeof(*p)); return fd; }
    blist_add_tail(&procs, &p->link);
    return fd;
}
/* mmap of a binder descriptor (kernel.c memory_map): the receive area, read-only, once per process. NULL with
 * *error 0: not a binder descriptor. */
struct memory_file* binder_mapping(struct open_file* description, uint64_t offset, uint64_t length, uint64_t prot, int* error) {
    struct proc* p = fd_object(description, &binder_operations); if (!p) return NULL;
    if (p->pid != task_pid() || offset) { *error = -22; return NULL; }
    if (prot & 2) { *error = -1; return NULL; }           /* Linux FORBIDDEN_MMAP_FLAGS: EPERM */
    if (p->mapped) { *error = -16; return NULL; }          /* EBUSY: already mapped */
    if (!p->memory) {
        p->memory = memory_file_create(2); if (!p->memory) { *error = -12; return NULL; }
        p->memory->size = length;
        p->size = length < MAX_AREA ? length : MAX_AREA; p->free_async = p->size / 2;
    } else if (length < p->size) { *error = -22; return NULL; }   /* a retry after a failed mmap */
    return p->memory;
}
void binder_mapped(struct open_file* description, uint64_t address) {
    struct proc* p = fd_object(description, &binder_operations);
    if (p) { p->user_base = address; p->mapped = true; }
}
