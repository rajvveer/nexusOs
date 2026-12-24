/* Readiness is driven by resource changes; watched descriptors are weak references.
 *
 * Nested epoll sets: a set can be reached in many ways (dup()ed descriptors, several levels), so every walk over them
 * carries a number and does its work once per set: event_ready answers from the first visit, a change wakes a set once,
 * and epoll_ctl's checks (depth, cycles, number of ways: Linux's limits) count each set and each file once. */
#include "native.h"
#include "../../kernel/string.h"

#define EDGE 0x80000000U
#define ONESHOT 0x40000000U
#define EXCLUSIVE 0x10000000U   /* kabi3: EPOLLEXCLUSIVE */
#define READY_BITS 0x23DFU
struct event { uint32_t events; uint64_t data; } __attribute__((packed));
struct event_poll;
#define NESTS 4U   /* Linux EP_MAX_NESTS: epoll sets below the outermost one */
struct watch {
    struct watch *next, *prev; struct open_file* description; int fd;
    struct event interest; uint32_t last, pending; bool armed, exclusive;   /* exclusive: EPOLLEXCLUSIVE */
    bool personal;                                  /* a signalfd: whether it is ready depends on who asks */
    void* source; struct event_poll* owner; struct watch *s_next, *s_prev; unsigned s_bucket;
    struct watch *d_next, *d_prev;                  /* by description: event_forget finds it whatever its source is by then */
    struct watch *r_next, *r_prev; bool on_ready;   /* the owner's ready list */
    struct event_poll* inner;                       /* the watched epoll set, if it is one, and its places in ... */
    struct watch *n_next, *n_prev, *o_next, *o_prev;   /* ... the owner's `nested` list and the inner set's `outer` list */
    uint64_t checked;                               /* ways_ok: its file was counted in this check */
};
/* watches: every watch, in the order they were added (fdinfo). ready: the watches a resource change made ready, or
 * that were just added or changed, oldest first; epoll_wait looks at these only (level-triggered ones stay on the
 * list while they are ready). scanned_at: when every watch was last looked at (FULL_SCAN_NS); a big set is looked at in
 * parts, `scan` is where the next part begins. */
struct event_poll {
    struct watch *watches, *last; unsigned count; struct watch *ready, *ready_last; unsigned ready_count; uint64_t scanned_at; struct watch* scan;
    struct watch* seek; unsigned seek_index;           /* event_poll_watch: the last one asked for */
    uint32_t uid;                                      /* whose watches they are (USER_WATCHES) */
    struct watch *nested, *outer;                      /* its watches on other sets; the watches of other sets on it */
    uint64_t looked, woken; bool was_ready;            /* struct walk: the answer of that look; the change it was woken for */
    uint64_t checked, counted; unsigned below; uint32_t ways[NESTS + 1];   /* epoll_ctl's checks (sets_below, ways_up) */
};
#define FULL_SCAN_NS 10000000ULL
#define SCAN_BUDGET 2048U   /* watches looked at without a sign from their source in one walk */
/* One walk over sets: `look` numbers a look at the state of the sets, `change` one change of a source that wakes them. */
struct walk { uint64_t look, change; unsigned left; };
static uint64_t looks, changes, checks;
struct event_counter { uint64_t value; bool semaphore; int id; };   /* id: fdinfo eventfd-id */
struct pollfd64 { int32_t fd; uint16_t events, returned; };
/* poll()/ppoll() callers hook each polled source so that only they are woken. */
/* struct poll_hook: native.h (iouring.c arms hooks too; `fired` counts the wake-ups) */
struct poll_item { struct pollfd64 request; struct open_file* description; struct poll_hook hook; };
_Static_assert(sizeof(struct event) == 12 && sizeof(struct pollfd64) == 8, "event ABI layout");
#define SOURCE_BUCKETS 512
static struct watch* watch_buckets[SOURCE_BUCKETS];
static struct watch* file_buckets[SOURCE_BUCKETS];   /* the watches again, by description */
static struct poll_hook* hook_buckets[SOURCE_BUCKETS];
static unsigned source_hash(const void* source) {
    uint64_t v = (uint64_t)(uintptr_t)source; v ^= v >> 21; v *= 0x9E3779B97F4A7C15ULL;
    return (unsigned)(v >> 55) & (SOURCE_BUCKETS - 1);
}
static void watch_index(struct watch* w) {
    w->s_bucket = source_hash(w->source); w->s_prev = NULL; w->s_next = watch_buckets[w->s_bucket];
    if (w->s_next) w->s_next->s_prev = w;
    watch_buckets[w->s_bucket] = w;
}
static void watch_unindex(struct watch* w) {
    if (w->s_prev) w->s_prev->s_next = w->s_next; else watch_buckets[w->s_bucket] = w->s_next;
    if (w->s_next) w->s_next->s_prev = w->s_prev;
    w->s_next = w->s_prev = NULL;
}
static void file_index(struct watch* w) {
    struct watch** bucket = &file_buckets[source_hash(w->description)];
    w->d_prev = NULL; w->d_next = *bucket; if (w->d_next) w->d_next->d_prev = w;
    *bucket = w;
}
static void file_unindex(struct watch* w) {
    if (w->d_prev) w->d_prev->d_next = w->d_next; else file_buckets[source_hash(w->description)] = w->d_next;
    if (w->d_next) w->d_next->d_prev = w->d_prev;
}
static void nest_link(struct watch* w) {
    struct event_poll *owner = w->owner, *inner = w->inner;
    w->n_next = owner->nested; if (w->n_next) w->n_next->n_prev = w;
    owner->nested = w;
    w->o_next = inner->outer; if (w->o_next) w->o_next->o_prev = w;
    inner->outer = w;
}
static void nest_unlink(struct watch* w) {
    if (w->n_prev) w->n_prev->n_next = w->n_next; else w->owner->nested = w->n_next;
    if (w->n_next) w->n_next->n_prev = w->n_prev;
    if (w->o_prev) w->o_prev->o_next = w->o_next; else w->inner->outer = w->o_next;
    if (w->o_next) w->o_next->o_prev = w->o_prev;
}
static void hook_index(struct poll_hook* h) {
    h->s_bucket = source_hash(h->source); h->s_prev = NULL; h->s_next = hook_buckets[h->s_bucket];
    if (h->s_next) h->s_next->s_prev = h;
    hook_buckets[h->s_bucket] = h; h->linked = true;
}
static void hook_unindex(struct poll_hook* h) {
    if (!h->linked) return;
    if (h->s_prev) h->s_prev->s_next = h->s_next; else hook_buckets[h->s_bucket] = h->s_next;
    if (h->s_next) h->s_next->s_prev = h->s_prev;
    h->linked = false;
}
static void ready_add(struct watch* w) {
    if (w->on_ready) return;
    struct event_poll* p = w->owner;
    w->on_ready = true; w->r_next = NULL; w->r_prev = p->ready_last;
    if (p->ready_last) p->ready_last->r_next = w; else p->ready = w;
    p->ready_last = w; p->ready_count++;
}
static void ready_del(struct watch* w) {
    if (!w->on_ready) return;
    struct event_poll* p = w->owner;
    if (w->r_prev) w->r_prev->r_next = w->r_next; else p->ready = w->r_next;
    if (w->r_next) w->r_next->r_prev = w->r_prev; else p->ready_last = w->r_prev;
    w->on_ready = false; w->r_next = w->r_prev = NULL; p->ready_count--;
}
static void wake_hooks(void* source) {
    for (struct poll_hook* h = hook_buckets[source_hash(source)]; h; h = h->s_next) if (h->source == source) { h->fired++; if (h->notify) h->notify(h); else task_wake_channel(h->channel); }
}
void event_hook_add(struct poll_hook* h, void* source, void* channel) { h->source = source; h->channel = channel; hook_index(h); }
void event_hook_remove(struct poll_hook* h) { hook_unindex(h); }
/* Something about an epoll set changed: its epoll_wait callers, pollers of its descriptor and epoll sets that watch it
 * (nested epoll) re-check. Once per change: nobody can have run in between. */
static void source_changed(void* source, uint32_t events, struct walk* k);
static void wake_poll(struct event_poll* poll, struct walk* k) {
    if (poll->woken == k->change) return;
    poll->woken = k->change; task_wake_channel(poll); source_changed(poll, 1, k);
}
void counter_destroy(struct event_counter* counter) { page_free((uint64_t)counter); }
void counter_signal(struct event_counter* counter) {   /* io_uring CQ notification (Linux eventfd_signal) */
    if (counter->value < ~0ULL - 1) counter->value++;
    task_wake_channel(counter); event_source_changed(counter, 1);
}
uint32_t counter_ready(struct event_counter* counter) { return (counter->value ? 1U : 0) | (counter->value < ~0ULL - 1 ? 4U : 0); }
static int create_counter(uint32_t value, uint64_t flags) {
    if (flags & ~(0x80000ULL | 0x800ULL | 1ULL)) return -22;
    struct event_counter* counter = (void*)page_alloc(); if (!counter) return -12;
    static int next_counter_id; counter->id = next_counter_id++ & 0x7FFFFFFF;
    counter->value = value; counter->semaphore = (flags & 1) != 0;
    int fd = fd_create_counter(counter, flags); if (fd < 0) page_free((uint64_t)counter);
    return fd;
}
int64_t counter_io(struct event_counter* counter, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, bool nonblock) {
    if (total < 8) return -22;
    uint64_t value = 0;
    if (write) {
        if (!iov_access(vectors, count, 0, 8, false)) return -14;
        iov_copy(vectors, count, 0, (void*)&value, 8, true);
        if (value == ~0ULL) return -22;
    }
    while (write ? value > ~0ULL - 1 - counter->value : !counter->value) {
        if (nonblock) return -11;
        int error = task_wait_channel(counter); if (error) return error;
    }
    if (write) counter->value += value;
    else {
        if (!iov_access(vectors, count, 0, 8, true)) return -14;
        value = counter->semaphore ? 1 : counter->value;
        iov_copy(vectors, count, 0, (void*)&value, 8, false); counter->value -= value;
    }
    task_wake_channel(counter); event_source_changed(counter, write ? 1 : 4); return 8;
}
static bool set_ready(struct event_poll* poll, struct walk* k);
static uint32_t refresh(struct watch* watch, uint32_t triggers, struct walk* k) {
    uint32_t ready = (watch->inner ? set_ready(watch->inner, k) ? 0x41U : 0 : fd_ready(watch->description)) & ((watch->interest.events & READY_BITS) | 24);
    if (triggers & 1) triggers |= 0x40;
    if (triggers & 4) triggers |= 0x100;
    if (watch->armed) watch->pending |= (ready & ~watch->last) | (ready & triggers);
    watch->last = ready; watch->pending &= ready;
    return !watch->armed ? 0 : watch->interest.events & EDGE ? watch->pending : ready;
}
/* The safety net: now and then every watch is looked at, so a source that changed without telling event_source_changed
 * is found no later than before the ready list existed. */
static void look_around(struct event_poll* poll, struct walk* k) {
    uint64_t now = native_clock_ns();
    if (now - poll->scanned_at < FULL_SCAN_NS || !k->left) return;
    poll->scanned_at = now;
    struct watch* w = poll->scan ? poll->scan : poll->watches;
    for (; w && k->left; w = w->next) { k->left--; if (!w->on_ready && refresh(w, 0, k)) ready_add(w); }
    poll->scan = w;
}
/* Is anything of the set ready? Only its ready list is looked at, and what is not ready any more leaves the list (the
 * next change of its source brings it back); a signalfd's answer may be another one for its owner, so that one stays. */
static bool set_ready(struct event_poll* poll, struct walk* k) {
    if (poll->looked == k->look) return poll->was_ready;
    poll->looked = k->look; poll->was_ready = false;
    look_around(poll, k);
    for (struct watch *w = poll->ready, *next; w; w = next) {
        next = w->r_next;
        if (refresh(w, 0, k)) { poll->was_ready = true; break; }
        if (!w->personal) ready_del(w);
        else if (k->left) k->left--;
        else break;
    }
    return poll->was_ready;
}
uint32_t event_ready(struct event_poll* poll) { struct walk k = {++looks, 0, SCAN_BUDGET}; return set_ready(poll, &k) ? 1 : 0; }
static void source_changed(void* source, uint32_t events, struct walk* k) {
    bool exclusive_woken = false;   /* kabi3: EPOLLEXCLUSIVE - an event wakes one waiting exclusive instance (Linux ep_poll_callback) */
    for (struct watch *w = watch_buckets[source_hash(source)], *next; w; w = next) {
        next = w->s_next;
        if (w->source != source) continue;
        k->look = ++looks;   /* a new look: this very change may have made a set ready that was looked at before */
        if (!refresh(w, events, k)) continue;
        ready_add(w);
        if (w->exclusive) {
            if (exclusive_woken || !task_channel_waiting(w->owner)) continue;
            exclusive_woken = true;
        }
        wake_poll(w->owner, k);
    }
    wake_hooks(source);
    if (fd_async_count) fd_async_event(source);   /* kabi3: O_ASYNC owners (kernel.c) */
}
void event_source_changed(void* source, uint32_t events) { struct walk k = {0, ++changes, SCAN_BUDGET}; source_changed(source, events, &k); }
static void remove_watch(struct watch* w) {
    struct event_poll* poll = w->owner;
    if (w->prev) w->prev->next = w->next; else poll->watches = w->next;
    if (w->next) w->next->prev = w->prev; else poll->last = w->prev;
    if (poll->scan == w) poll->scan = w->next;
    poll->seek = NULL;
    ready_del(w); watch_unindex(w); file_unindex(w); if (w->inner) nest_unlink(w);
    poll->count--; object_uncharge(poll->uid, USER_WATCHES, 1); kfree(w, sizeof(*w));
}
void event_forget(struct open_file* description) {
    /* By description, not by event source: the source can be another one than when the watch was added (a device that
     * went away, a descriptor that joined another connection), and a watch left behind would point to a freed page. */
    struct walk k = {0, ++changes, SCAN_BUDGET};
    for (struct watch *w = file_buckets[source_hash(description)], *next; w; w = next) {
        next = w->d_next;
        if (w->description != description) continue;
        struct event_poll* owner = w->owner;
        remove_watch(w); wake_poll(owner, &k);
    }
}
void event_destroy(struct event_poll* poll) {
    while (poll->watches) remove_watch(poll->watches);
    if (poll->outer) panic("epoll set destroyed while another one watches it");   /* event_forget came first */
    struct walk k = {0, ++changes, SCAN_BUDGET}; wake_poll(poll, &k); page_free((uint64_t)poll);
}
static int create(uint64_t flags) {
    if (flags & ~0x80000ULL) return -22;
    struct event_poll* poll = (void*)page_alloc(); if (!poll) return -12;
    memset(poll, 0, sizeof(*poll)); poll->uid = task_kernel_uid();
    int fd = fd_create_epoll(poll, flags != 0);
    if (fd < 0) page_free((uint64_t)poll);
    return fd;
}
/* The longest chain of epoll sets below `p` (0: it watches none; Linux ep_loop_check_proc). More than NESTS: too deep, or
 * `top` is among them (a cycle). */
static unsigned sets_below(struct event_poll* p, const struct event_poll* top, unsigned depth, uint64_t check) {
    if (p == top || depth > NESTS) return NESTS + 1;
    if (p->checked == check) return p->below;
    p->checked = check; p->below = 0;
    unsigned deepest = 0;
    for (struct watch* w = p->nested; w && deepest <= NESTS; w = w->n_next) { unsigned d = 1 + sets_below(w->inner, top, depth + 1, check); if (d > deepest) deepest = d; }
    return p->below = deepest;
}
/* The ways from a set up to outermost sets, counted by length (length 0: it is one itself). */
static void ways_up(struct event_poll* p, uint64_t check) {
    if (p->counted == check) return;
    p->counted = check; memset(p->ways, 0, sizeof(p->ways));
    if (!p->outer) p->ways[0] = 1;
    for (struct watch* w = p->outer; w; w = w->o_next) {
        ways_up(w->owner, check);
        for (unsigned k = 0; k < NESTS; k++) if ((p->ways[k + 1] += w->owner->ways[k]) > 0xFFFF) p->ways[k + 1] = 0xFFFF;
    }
}
/* Linux reverse_path_check: a change of one file may reach any number of sets directly, but only so many through nested
 * ones. ways_ok looks at every file watched in `p` and in the sets below it. */
static bool file_ways_ok(const struct watch* file, uint64_t check) {
    static const uint32_t limits[NESTS + 1] = {0, 500, 100, 50, 10};
    uint32_t total[NESTS + 1] = {0};
    for (struct watch* w = file_buckets[source_hash(file->description)]; w; w = w->d_next) {
        if (w->description != file->description) continue;
        w->checked = check; ways_up(w->owner, check);
        for (unsigned k = 1; k <= NESTS; k++) if ((total[k] += w->owner->ways[k]) > limits[k]) return false;
    }
    return true;
}
static bool ways_ok(struct event_poll* p, uint64_t check) {
    if (p->checked == check) return true;
    p->checked = check;
    for (struct watch* w = p->watches; w; w = w->next)
        if (w->inner ? !ways_ok(w->inner, check) : w->checked != check && !file_ways_ok(w, check)) return false;
    return true;
}
/* Linux fs.epoll.max_user_watches: 4 % of the memory, but never so many that one walk over them holds everybody up. */
static uint64_t watches_limit(void) {
    uint64_t limit = memory_total_pages() * 4096 / 25 / sizeof(struct watch);
    return limit < 1024 ? 1024 : limit > 524288 ? 524288 : limit;
}
static int control(struct event_poll* poll, int operation, int fd, uint64_t address) {
    struct open_file* target = fd_lookup((uint64_t)(int64_t)fd); if (!target) return -9;
    if (fd_status_flags(target) & 0x200000) return -9;   /* kabi3: an O_PATH descriptor (LTP epoll_ctl06) */
    struct event_poll* inner = fd_epoll(target);
    if (inner == poll) return -22;
    /* Linux EPOLL_MAX_NESTS: at most 4 epoll sets below the outermost one, and no cycles (ELOOP). */
    if (operation == 1 && inner) {
        uint64_t check = ++checks; unsigned above = NESTS; ways_up(poll, check);
        while (above && !poll->ways[above]) above--;
        if (above + 1 + sets_below(inner, poll, 0, check) > NESTS) return -40;
    }
    bool fd_epollable(struct open_file* f);   /* kernel.c (abi3b: + /proc mounts files) */
    if (!fd_epollable(target)) return -1;
    if (operation < 1 || operation > 3) return -22;
    struct event event = {0};
    if (operation != 2) {
        if (!accessible(address, sizeof(event), false)) return -14;
        copy_from_user(&event, (void*)address, sizeof(event));
        /* kabi3: EPOLLEXCLUSIVE only on EPOLL_CTL_ADD, not for an epoll target, with IN/OUT/ERR/HUP/WAKEUP/ET (Linux ep_ctl) */
        if ((event.events & EXCLUSIVE) && (operation != 1 || fd_epoll(target) || (event.events & ~(1U | 4U | 8U | 16U | 0x20000000U | EDGE | EXCLUSIVE)))) return -22;
        if (event.events & ~(READY_BITS | EDGE | ONESHOT | 0x20000000U | EXCLUSIVE)) return -22;
        event.events &= ~0x20000000U; /* EPOLLWAKEUP has no effect without suspend-block privilege. */
    }
    /* the watch of (fd, description) in this set: through the description's index, not along the set's whole list */
    struct watch* w = file_buckets[source_hash(target)];
    while (w && (w->owner != poll || w->fd != fd || w->description != target)) w = w->d_next;
    if (operation == 1 && w) return -17;
    if (operation != 1 && !w) return -2;
    if (operation == 3 && w->exclusive) return -22;   /* an exclusive watch cannot be modified */
    struct walk k = {++looks, ++changes, SCAN_BUDGET};
    if (operation == 2) remove_watch(w);
    else {
        void* source = fd_event_source(target);
        if (!w) {
            if (!object_charge(poll->uid, USER_WATCHES, 1, watches_limit())) return -28;
            w = kalloc(sizeof(*w)); if (!w) { object_uncharge(poll->uid, USER_WATCHES, 1); return -12; }
            w->fd = fd; w->description = target; poll->count++;
            w->exclusive = (event.events & EXCLUSIVE) != 0; event.events &= ~EXCLUSIVE; w->personal = signalfd_descriptor(target);
            w->prev = poll->last; if (poll->last) poll->last->next = w; else poll->watches = w;
            poll->last = w;
            w->source = source; w->owner = poll; watch_index(w); file_index(w);
            if (inner) { w->inner = inner; nest_link(w); }
            uint64_t check = ++checks;
            if (inner ? !ways_ok(inner, check) : poll->outer && !file_ways_ok(w, check)) { remove_watch(w); return -22; }
        } else if (w->source != source) { watch_unindex(w); w->source = source; watch_index(w); }   /* what it reports changes of is another one now */
        w->interest = event; w->armed = true; w->last = w->pending = 0; refresh(w, 0, &k);
        ready_add(w);   /* its state is looked at by the next epoll_wait */
    }
    wake_poll(poll, &k); return 0;
}
/* What a user holds of kernel objects no resource limit covers (native.h USER_*). A record lives while a count is not zero. */
struct user_use { struct user_use* next; uint64_t used[USER_KINDS]; uint32_t uid; };
static struct user_use* user_uses;
bool object_charge(uint32_t uid, unsigned kind, uint64_t amount, uint64_t limit) {
    struct user_use* u = user_uses; while (u && u->uid != uid) u = u->next;
    if (amount > limit || (u && u->used[kind] > limit - amount)) return false;
    if (!u) { u = kalloc(sizeof(*u)); if (!u) return false; u->uid = uid; u->next = user_uses; user_uses = u; }
    u->used[kind] += amount; return true;
}
void object_uncharge(uint32_t uid, unsigned kind, uint64_t amount) {
    struct user_use** link = &user_uses; while (*link && (*link)->uid != uid) link = &(*link)->next;
    struct user_use* u = *link; if (!u || u->used[kind] < amount) panic("user accounting underflow");
    u->used[kind] -= amount;
    for (unsigned k = 0; k < USER_KINDS; k++) if (u->used[k]) return;
    *link = u->next; kfree(u, sizeof(*u));
}
static uint64_t deadline_ms(int32_t timeout) { return timeout > 0 ? native_clock_ns() + (uint64_t)timeout * 1000000 : 0; }
static int wait_events(struct event_poll* poll, uint64_t address, int maximum, int32_t timeout) {
    if (maximum <= 0 || maximum > 0x7FFFFFFF / (int)sizeof(struct event)) return -22;
    if (!user_range(address, (uint64_t)maximum * sizeof(struct event))) return -14;
    uint64_t deadline = deadline_ms(timeout);
    for (;;) {
        int count = 0; struct walk k = {++looks, 0, SCAN_BUDGET};
        look_around(poll, &k);
        unsigned visits = poll->ready_count;
        while (visits-- && poll->ready && count < maximum) {
            struct watch* w = poll->ready;
            uint32_t ready = refresh(w, 0, &k);
            if (!ready) { ready_del(w); continue; }
            uint64_t output = address + (uint64_t)count * sizeof(struct event);
            if (!accessible(output, sizeof(struct event), true)) return count ? count : -14;
            struct event event = {ready, w->interest.data}; if (copy_to_user((void*)output, &event, sizeof(event))) return count ? count : -14; count++;
            w->pending = 0; if (w->interest.events & ONESHOT) w->armed = false;
            /* reported: an edge-triggered or disarmed watch leaves the list until its source changes again; a
             * level-triggered one goes to the end and is looked at again by the next epoll_wait */
            ready_del(w);
            if (w->armed && !(w->interest.events & EDGE)) ready_add(w);
        }
        if (count || !timeout) return count;
        int error = task_wait_until(poll, deadline);
        if (error) return error == -110 ? 0 : error;
    }
}
/* Wait on `count` requests (user array at `address`, or a kernel array `requests` for select). */
static int poll_requests(uint64_t address, struct pollfd64* requests, uint64_t count, uint64_t deadline, bool immediate) {
    if (count > 0x7FFFFFFF / sizeof(struct poll_item)) return -22;
    if (count && !requests && !accessible(address, count * sizeof(struct pollfd64), true)) return -14;
    struct poll_item* items = count ? (void*)arena_alloc(count * sizeof(*items)) : NULL;
    if (count && !items) return -12;
    for (uint64_t i = 0; i < count; i++) {
        if (requests) memcpy(&items[i].request, &requests[i], sizeof(struct pollfd64));
        else copy_from_user(&items[i].request, (void*)(address + i * sizeof(struct pollfd64)), sizeof(struct pollfd64));
        if (items[i].request.fd >= 0) items[i].description = fd_peek((uint64_t)items[i].request.fd);
        if (items[i].description) {
            fd_pin(items[i].description);
            items[i].hook.source = fd_event_source(items[i].description); items[i].hook.channel = items; items[i].hook.notify = NULL; hook_index(&items[i].hook);
        }
    }
    int result;
    for (;;) {
        result = 0;
        for (uint64_t i = 0; i < count; i++) {
            struct poll_item* item = &items[i];
            item->request.returned = item->request.fd < 0 ? 0 : !item->description ? 32 :
                fd_ready(item->description) & (item->request.events | 24);
            if (item->request.returned) result++;
        }
        if (result || immediate) break;
        int error = task_wait_until(items ? (void*)items : (void*)&items, deadline);
        if (error) { result = error == -110 ? 0 : error; break; }
    }
    if (result >= 0 && count && requests) for (uint64_t i = 0; i < count; i++) requests[i].returned = items[i].request.returned;
    else if (result >= 0 && count) {
        if (!accessible(address, count * sizeof(struct pollfd64), true)) result = -14;
        else for (uint64_t i = 0; i < count; i++)
            copy_to_user((void*)(address + i * sizeof(struct pollfd64) + 6), &items[i].request.returned, 2);
    }
    for (uint64_t i = 0; i < count; i++) if (items[i].description) { hook_unindex(&items[i].hook); fd_unpin(items[i].description); }
    arena_free((uint64_t)items, count * sizeof(*items)); return result;
}
static int poll_files(uint64_t address, uint64_t count, uint64_t deadline, bool immediate) {
    if (count > task_rlimit_soft(7)) return -22;   /* Linux do_sys_poll: more than RLIMIT_NOFILE (it is kernel memory per entry) */
    return poll_requests(address, NULL, count, deadline, immediate);
}
/* select(2)/pselect6(2): fd_set bitmaps mapped onto poll requests (Linux POLLIN_SET/POLLOUT_SET/POLLEX_SET). The caller's
 * sets are read once, into the kernel: another of its threads can change them at any moment, also between two passes. */
static bool fdset_test(const uint64_t* set, int fd) { return set[fd / 64] >> (fd % 64) & 1; }
static void fdset_set(uint64_t* set, int fd) { set[fd / 64] |= 1ULL << (fd % 64); }
static int64_t select_call(struct registers* r) {
    int nfds = (int)r->rdi; uint64_t sets[3] = {r->rsi, r->rdx, r->r10}, timeout = r->r8;
    if (nfds < 0 || (uint64_t)nfds > task_resource_soft(7) || nfds > 0x100000) return -22;
    unsigned bytes = ((unsigned)nfds + 63) / 64 * 8;
    for (unsigned k = 0; k < 3; k++) if (sets[k] && bytes && !accessible(sets[k], bytes, true)) return -14;
    uint64_t deadline = 0, now = native_clock_ns(); bool immediate = false;
    if (timeout) {
        if (!accessible(timeout, 16, true)) return -14;
        int64_t value[2]; copy_from_user(value, (void*)timeout, 16);
        uint64_t unit = r->rax == 23 ? 1000 : 1;
        if (value[0] < 0 || value[1] < 0 || (uint64_t)value[1] >= 1000000000ULL / unit) return -22;
        uint64_t seconds = (uint64_t)value[0], ns = (uint64_t)value[1] * unit;
        uint64_t duration = seconds > (~0ULL - ns) / 1000000000 ? ~0ULL : seconds * 1000000000 + ns;
        immediate = !duration; deadline = duration > ~0ULL - now ? ~0ULL : now + duration;
    }
    if (r->rax == 270 && r->r9) {
        if (!accessible(r->r9, 16, false)) return -14;
        uint64_t mask[2]; copy_from_user(mask, (void*)r->r9, 16);
        if (mask[0]) { int error = signals_wait_mask(mask[0], mask[1]); if (error) return error; }
    }
    /* in, out, ex: zeroed, so a set that was not given is empty */
    uint64_t* map = bytes ? kalloc(3ULL * bytes) : NULL; if (bytes && !map) return -12;
    uint64_t* own[3] = {map, map + bytes / 8, map + 2 * (bytes / 8)};
    for (unsigned k = 0; k < 3; k++) if (sets[k] && bytes && copy_from_user(own[k], (const void*)sets[k], bytes)) { kfree(map, 3ULL * bytes); return -14; }
    unsigned count = 0;
    for (int fd = 0; fd < nfds; fd++) if (fdset_test(own[0], fd) || fdset_test(own[1], fd) || fdset_test(own[2], fd)) count++;
    struct pollfd64* requests = count ? (void*)arena_alloc(count * sizeof(*requests)) : NULL;
    if (count && !requests) { kfree(map, 3ULL * bytes); return -12; }
    unsigned used = 0;
    for (int fd = 0; fd < nfds; fd++) {
        uint16_t events = 0;
        if (fdset_test(own[0], fd)) events |= 0x41;   /* POLLIN | POLLRDNORM */
        if (fdset_test(own[1], fd)) events |= 0x104;  /* POLLOUT | POLLWRNORM */
        if (fdset_test(own[2], fd)) events |= 0x2;    /* POLLPRI */
        if (!events) continue;
        if (!fd_peek((uint64_t)fd)) { arena_free((uint64_t)requests, count * sizeof(*requests)); kfree(map, 3ULL * bytes); return -9; }
        requests[used++] = (struct pollfd64){fd, events, 0};
    }
    int result = poll_requests(0, requests, count, deadline, immediate);
    if (result >= 0) {
        if (bytes) memset(map, 0, 3ULL * bytes);
        result = 0;
        for (unsigned i = 0; i < count; i++) {
            int fd = requests[i].fd; uint16_t ready = requests[i].returned;
            bool in = (requests[i].events & 1) && (ready & (0x1 | 0x40 | 0x80 | 0x10 | 0x8));
            bool out = (requests[i].events & 4) && (ready & (0x4 | 0x100 | 0x200 | 0x8));
            bool ex = (requests[i].events & 2) && (ready & 0x2);
            if (in) { fdset_set(own[0], fd); result++; }
            if (out) { fdset_set(own[1], fd); result++; }
            if (ex) { fdset_set(own[2], fd); result++; }
        }
        for (unsigned k = 0; k < 3; k++) if (sets[k] && bytes && (!accessible(sets[k], bytes, true) || copy_to_user((void*)sets[k], own[k], bytes))) result = -14;
    }
    if (count) arena_free((uint64_t)requests, count * sizeof(*requests));
    if (map) kfree(map, 3ULL * bytes);
    if (timeout && result != -14 && !(task_personality() & 0x4000000U) && accessible(timeout, 16, true)) {   /* kabi3: STICKY_TIMEOUTS keeps it (Linux poll_select_finish; LTP personality02) */
        uint64_t later = native_clock_ns(), remaining = deadline > later ? deadline - later : 0;
        int64_t value[2] = {(int64_t)(remaining / 1000000000), (int64_t)(remaining % 1000000000 / (r->rax == 23 ? 1000 : 1))};
        copy_to_user((void*)timeout, value, 16);
    }
    return result;
}
int64_t event_call(struct registers* r) {
    if (r->rax == 23 || r->rax == 270) return select_call(r);
    if (r->rax == 7) {
        uint64_t deadline = deadline_ms((int32_t)r->rdx); task_restart_deadline(&deadline);
        int result = poll_files(r->rdi, r->rsi, deadline, (int32_t)r->rdx == 0);
        if (result == -4 && deadline) task_restart_note(deadline);
        return result;
    }
    if (r->rax == 271) {
        uint64_t deadline = 0; bool immediate = false;
        if (r->rdx) {
            if (!accessible(r->rdx, 16, true)) return -14;
            int64_t timeout[2]; copy_from_user(timeout, (void*)r->rdx, sizeof(timeout));
            if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= 1000000000) return -22;
            uint64_t seconds = timeout[0], ns = timeout[1], now = native_clock_ns();
            uint64_t duration = seconds > (~0ULL - ns) / 1000000000 ? ~0ULL : seconds * 1000000000 + ns;
            immediate = !duration; deadline = duration > ~0ULL - now ? ~0ULL : now + duration;
        }
        int result = signals_wait_mask(r->r10, r->r8); if (result) return result;
        result = poll_files(r->rdi, r->rsi, deadline, immediate);
        if (r->rdx) {
            if (!accessible(r->rdx, 16, true)) return -14;
            uint64_t now = native_clock_ns(), remaining = deadline > now ? deadline - now : 0;
            uint64_t timeout[2] = {remaining / 1000000000, remaining % 1000000000}; copy_to_user((void*)r->rdx, timeout, sizeof(timeout));
        }
        return result;
    }
    if (r->rax == 291) return create(r->rdi);
    if (r->rax == 284 || r->rax == 290) return create_counter((uint32_t)r->rdi, r->rax == 290 ? r->rsi : 0);
    if (r->rax == 213) return (int32_t)r->rdi <= 0 ? -22 : create(0);
    struct open_file* description = fd_lookup(r->rdi); if (!description) return -9;
    struct event_poll* poll = fd_epoll(description); if (!poll) return -22;
    fd_pin(description); int result;
    if (r->rax == 233) result = control(poll, (int32_t)r->rsi, (int32_t)r->rdx, r->r10);
    else {
        result = r->rax == 281 ? signals_wait_mask(r->r8, r->r9) : 0;
        if (!result) result = wait_events(poll, r->rsi, (int32_t)r->rdx, (int32_t)r->r10);
    }
    fd_unpin(description); return result;
}
/* fdinfo.c (/proc/PID/fdinfo of eventfd and epoll descriptions) */
uint64_t counter_fdinfo(struct event_counter* counter, bool* semaphore, int* id) { *semaphore = counter->semaphore; *id = counter->id; return counter->value; }
bool event_poll_watch(struct event_poll* poll, unsigned index, int* fd, uint32_t* events, uint64_t* data, struct open_file** description) {
    struct watch* w = poll->watches; unsigned at = 0;
    if (poll->seek && poll->seek_index <= index) { w = poll->seek; at = poll->seek_index; }   /* asked for in turn: on from the last one */
    while (w && at < index) { w = w->next; at++; }
    if (!w) return false;
    poll->seek = w; poll->seek_index = index;
    *fd = w->fd; *events = w->interest.events; *data = w->interest.data; *description = w->description; return true;
}
