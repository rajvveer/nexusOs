/* The kernel's Bluetooth stack (arch/x86_64/bluetooth.c and bt_*.c, unchanged) on the build PC, without a VM. This file is
 * the kernel around it - memory, descriptors, clock, credentials, the worker's stack - and runs the hostile peer and the
 * program without rights of arch/x86_64/bluez_user.c against it: tests/test_bt_host.py cuts them out of that program
 * (hostile.inc), so the VM campaign (tests/test_x64_bluez.py) and this test check the same cases. After it two controllers
 * in range of each other, both driven by this stack: what must work (pairing, stored keys, transfers), a device that lies,
 * and random use of all of it while packets are damaged, repeated and lost ("bad lines", each from its own seed).
 * Every object ends where an inaccessible page begins and its address is not used again, so an access behind an object or
 * after its release ends the test at that instruction. The clock is a counter: nothing waits, every run is the same. */
#define NEXUS_HOST_TEST 1
#include "../arch/x86_64/bt.h"
#include "../arch/x86_64/hwnode.h"
#include "../kernel/string.h"
#include "../kernel/vga.h"
#undef NULL
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
/* <windows.h> and the kernel's headers use the same names for different things */
__declspec(dllimport) void* VirtualAlloc(void* address, size_t bytes, uint32_t type, uint32_t protection);
__declspec(dllimport) int VirtualFree(void* address, size_t bytes, uint32_t type);
__declspec(dllimport) void* ConvertThreadToFiber(void* argument);
__declspec(dllimport) void* CreateFiber(size_t stack, void (*start)(void*), void* argument);
__declspec(dllimport) void SwitchToFiber(void* fiber);
__declspec(dllimport) void* AddVectoredExceptionHandler(uint32_t first, int32_t (*handler)(void* pointers));
__declspec(dllimport) uint16_t RtlCaptureStackBackTrace(uint32_t skip, uint32_t count, void** trace, uint32_t* hash);
__declspec(dllimport) uint32_t SymSetOptions(uint32_t options);
__declspec(dllimport) int SymInitialize(void* process, const char* path, int invade);
__declspec(dllimport) int SymFromAddr(void* process, uint64_t address, uint64_t* offset, void* symbol);
__declspec(dllimport) int SymGetLineFromAddr64(void* process, uint64_t address, uint32_t* offset, void* line);

void bluetooth_init(void); void bluetooth_poll(uint64_t now); unsigned bluetooth_live_objects(void);

static uint64_t now_ns = 1000000000ULL, step_ns = 1000000ULL;              /* 1 ms of waiting per step */
static uint32_t caller_uid, caller = 100; static uint64_t caller_namespace;
static bool verbose;
static void give_up(const char* text) { printf("BT HOST: %s\n", text); fflush(stdout); _Exit(3); }

static char folder[400];                                                    /* of this program: its symbols are there */
static void print_places(void* const* trace, unsigned n) {                  /* return addresses as functions and lines */
    static bool ready; void* self = (void*)(int64_t)-1; if (!ready) { SymSetOptions(0x12); SymInitialize(self, folder, 1); ready = true; }
    for (unsigned i = 0; i < n; i++) {
        struct { uint32_t size, type; uint64_t reserved[2]; uint32_t index, bytes; uint64_t base; uint32_t flags; uint64_t value, address; uint32_t reg, scope, tag, length, capacity; char name[200]; } symbol = {.size = 88, .capacity = 199};
        struct { uint32_t size; void* key; uint32_t number; const char* file; uint64_t address; } line = {.size = 40}; uint64_t offset; uint32_t column;
        if (SymFromAddr(self, (uint64_t)trace[i] - 1, &offset, &symbol) && SymGetLineFromAddr64(self, (uint64_t)trace[i] - 1, &column, &line)) printf("  %s  %s:%u\n", symbol.name, line.file, line.number);
    }
}

/* ---------- memory ---------- */
#define PAGE 4096ULL
struct block { uint64_t magic, bytes, total; struct block *next, *previous; void* made_by[8]; };   /* first page of a reservation; the object follows, its end at the guard page */
static struct block* all_blocks;
static unsigned blocks; static uint64_t block_bytes, block_peak, blocks_ever;
uint64_t arena_alloc(uint64_t bytes) {
    uint64_t data = (bytes + PAGE - 1) & ~(PAGE - 1), total = PAGE + data + PAGE;
    struct block* b = VirtualAlloc(NULL, total, 0x2000, 1);                /* reserve */
    if (!b || !VirtualAlloc(b, PAGE + data, 0x1000, 4)) return 0;          /* commit: zeroed, as the kernel's pages */
    *b = (struct block){.magic = 0x626C6F636BULL, .bytes = bytes, .total = total, .next = all_blocks}; if (all_blocks) all_blocks->previous = b;
    all_blocks = b; RtlCaptureStackBackTrace(2, 8, b->made_by, NULL); blocks++; blocks_ever++; block_bytes += bytes; if (block_bytes > block_peak) block_peak = block_bytes;
    return (uint64_t)b + PAGE + data - ((bytes + 15) & ~15ULL);
}
void arena_free(uint64_t address, uint64_t bytes) {
    struct block* b = (void*)(address & ~0xFFFFULL);                       /* reservations begin at 64 KiB; a released one faults here */
    if (b->magic != 0x626C6F636BULL || b->bytes != bytes) give_up("an object is released with another size than it was made with");
    if (b->next) b->next->previous = b->previous;
    if (b->previous) b->previous->next = b->next; else all_blocks = b->next;
    blocks--; block_bytes -= bytes;
    static void* resting[1U << 14]; static unsigned at; VirtualFree(b, b->total, 0x4000);
    if (resting[at]) VirtualFree(resting[at], 0, 0x8000);                  /* the address of an object rests for 16,384 releases */
    resting[at] = b; at = (at + 1) % (1U << 14);
}
bool smap_enabled;
uint64_t uaccess_copy(void* to, const void* from, uint64_t n) { memcpy(to, from, n); return 0; }
bool usercopy_check(const void* kernel, uint64_t n, bool to_user) { (void)kernel; (void)n; (void)to_user; return true; }
bool accessible(uint64_t address, uint64_t size, bool write) { (void)write; return address >= 0x10000 && address < UACCESS_END && size <= UACCESS_END - address; }

/* ---------- descriptors ---------- */
struct open_file { const struct object_operations* operations; void* object; uint64_t flags; unsigned references; struct input_reader reader; };
static struct open_file *files[256], *looked_up[16]; static unsigned looked_up_count;
static const struct hwnode_ops* node_operations; static hwnode_vectors_fn node_vectors;
int hwnode_add(const char* path, unsigned major, unsigned minor, unsigned cookie, unsigned mode, uint32_t uid, const struct hwnode_ops* ops, const char* subsystem) {
    (void)path; (void)major; (void)minor; (void)cookie; (void)mode; (void)uid; (void)subsystem; node_operations = ops; return 0;
}
void hwnode_set_write_vectors(int slot, hwnode_vectors_fn fn) { (void)slot; node_vectors = fn; }
static int file_open(const struct object_operations* operations, void* object, uint64_t flags) {
    for (int fd = 3; fd < 256; fd++) if (!files[fd]) {
        struct open_file* f = calloc(1, sizeof(*f)); if (!f) return -12;
        *f = (struct open_file){.operations = operations, .object = object, .flags = flags & ~0x80000ULL, .references = 1}; files[fd] = f; return fd;
    }
    return -24;
}
int fd_create_object(const struct object_operations* operations, void* object, uint64_t flags, const char* path) { (void)path; return file_open(operations, object, flags); }
void* fd_object(struct open_file* f, const struct object_operations* operations) { return f && operations && f->operations == operations ? f->object : NULL; }
uint64_t fd_status_flags(struct open_file* f) { return f->flags; }
void fd_pin(struct open_file* f) { f->references++; }
void fd_unpin(struct open_file* f) {
    if (!f->references) give_up("a descriptor is released twice");
    if (--f->references) return;
    if (f->operations) { if (f->operations->release) f->operations->release(f->object); } else node_operations->close(0, f->flags, &f->reader);
    free(f);
}
struct open_file* fd_lookup(uint64_t fd) {                                  /* stays referenced until the call returns */
    struct open_file* f = fd < 256 ? files[fd] : NULL; if (!f) return NULL;
    if (looked_up_count == 16) give_up("too many descriptors in one call");
    looked_up[looked_up_count++] = f; fd_pin(f); return f;
}

/* ---------- time, tasks, the worker ---------- */
static void* woken[64]; static unsigned woken_count;
static void pass(uint64_t ns) { now_ns += ns; bluetooth_poll(now_ns); }     /* the scheduler loop */
uint64_t native_clock_ns(void) { return now_ns; }
uint64_t native_realtime_ns(void) { return 1700000000000000000ULL + now_ns; }
void task_wake_channel(void* channel) { woken[woken_count++ % 64] = channel; }
void event_source_changed(void* source, uint32_t events) { (void)source; (void)events; }
int task_wait_until(void* channel, uint64_t deadline) {
    uint64_t end = deadline ? deadline : now_ns + 120000000000ULL;
    while (now_ns < end) {
        unsigned before = woken_count; pass(step_ns);
        for (unsigned i = before; i != woken_count; i++) if (woken[i % 64] == channel) return 0;
    }
    if (!deadline) give_up("a call sleeps for ever");
    return -110;
}
int task_wait_channel(void* channel) { return task_wait_until(channel, 0); }
void task_yield(void) { pass(1000); }
uint32_t task_tid(void) { return caller; }
uint32_t task_kernel_uid(void) { return caller_uid; }
uint64_t task_net_namespace(void) { return caller_namespace; }
const char* task_executable(uint32_t tid) { (void)tid; return "/bin/hw64"; }
bool netlink_admin(void) { return !caller_uid; }
struct credentials* credentials_current(void) { return (void*)&caller_uid; }
bool credentials_capable(struct credentials* c, struct user_namespace* space, unsigned capability) { (void)c; (void)space; (void)capability; return !caller_uid; }
bool native_random_available(void) { return true; }
bool native_random(void* output, uint64_t length) {
    static uint64_t state = 0x9E3779B97F4A7C15ULL; uint8_t* p = output;
    while (length--) { state ^= state << 13; state ^= state >> 7; state ^= state << 17; *p++ = (uint8_t)(state >> 32); }
    return true;
}
void vga_print(const char* text) { if (verbose || strstr(text, "FAIL")) { fputs(text, stdout); if (strstr(text, "FAIL")) give_up("the kernel reports a failure"); } }
static void *main_fiber, *worker_fiber; static bool on_worker;
static void worker_entry(void* start) { ((void (*)(void))start)(); give_up("the worker returned"); }
void usb_context_switch(uint64_t* save, uint64_t load) {                    /* the kernel's stacks are fibers here */
    (void)save;
    if (!main_fiber) main_fiber = ConvertThreadToFiber(NULL);
    if (on_worker) { on_worker = false; SwitchToFiber(main_fiber); return; }
    if (!worker_fiber) worker_fiber = CreateFiber(1U << 20, worker_entry, (void*)((uint64_t*)load)[6]);   /* bluetooth.c worker_init: six registers, then the entry */
    on_worker = true; SwitchToFiber(worker_fiber);
}

/* ---------- system calls of the program ---------- */
enum { SOCK_STREAM = 1, SOCK_RAW = 3, SOCK_SEQPACKET = 5, SOCK_NONBLOCK = 0x800, SOCK_CLOEXEC = 0x80000, SOL_SOCKET = 1, SO_ERROR = 4, O_RDWR = 2, O_NONBLOCK = 0x800,
       POLLIN = 1, POLLOUT = 4, WNOHANG = 1, SYS_sendto = 44, CLONE_NEWNET = 0x40000000 };
#undef errno
#undef EAGAIN
#undef EINVAL
#undef EMFILE
#undef EMSGSIZE
#undef EAFNOSUPPORT
#undef EINPROGRESS
enum { EAGAIN = 11, EINVAL = 22, EMFILE = 24, EMSGSIZE = 90, EAFNOSUPPORT = 97, EINPROGRESS = 115 };
typedef uint32_t socklen_t;
struct pollfd { int fd; short events, revents; };
struct iovec { void* iov_base; size_t iov_len; };
struct msghdr { void* msg_name; socklen_t msg_namelen; struct iovec* msg_iov; size_t msg_iovlen; void* msg_control; size_t msg_controllen; int msg_flags; };
static int host_errno;
static int64_t leave(int64_t result) {
    while (looked_up_count) fd_unpin(looked_up[--looked_up_count]);
    pass(20000);
    if (result < 0) { host_errno = (int)-result; return -1; }
    return result;
}
#define U(value) ((uint64_t)(value))
static int64_t call(uint64_t number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct registers r = {.rax = number, .rdi = a, .rsi = b, .rdx = c, .r10 = d, .r8 = e, .r9 = f}; return leave(bluetooth_call(&r));
}
static int host_open(const char* path, int flags) {
    if (strcmp(path, "/dev/vhci")) give_up(path);
    int e = node_operations->open_check(0, U(flags)); if (e) return (int)leave(e);
    int fd = file_open(NULL, NULL, U(flags)); if (fd >= 0) node_operations->open(0, U(flags), &files[fd]->reader);
    return (int)leave(fd);
}
static int64_t transfer(int fd, uint64_t address, uint64_t n, bool write) {
    struct open_file* f = fd_lookup(U(fd)); if (!f) return leave(-9);
    struct iovec64 v = {address, n};
    return leave(f->operations ? f->operations->io(f->object, &v, 1, n, write, f->flags) : node_operations->io(0, &f->reader, address, n, write, f->flags));
}
static int host_close(int fd) { struct open_file* f = fd >= 0 && fd < 256 ? files[fd] : NULL; if (!f) return (int)leave(-9); files[fd] = NULL; fd_unpin(f); return (int)leave(0); }
static int host_poll(struct pollfd* p, unsigned count, int ms) {
    uint64_t end = now_ns + (ms > 0 ? U(ms) * 1000000ULL : 0);
    for (;;) {
        int ready = 0;
        for (unsigned i = 0; i < count; i++) {
            struct open_file* f = p[i].fd >= 0 && p[i].fd < 256 ? files[p[i].fd] : NULL;
            uint32_t events = !f ? 32U : f->operations ? f->operations->ready(f->object) : node_operations->ready(0, &f->reader);
            p[i].revents = (short)(events & ((uint32_t)p[i].events | 56U)); ready += p[i].revents != 0;
        }
        if (ready || now_ns >= end) return ready;
        pass(step_ns);
    }
}
static const char* host_strerror(int number) { static char text[4][24]; static unsigned at; char* t = text[at++ % 4]; snprintf(t, sizeof(text[0]), "errno %d", number); return t; }
#define errno host_errno
#define strerror host_strerror
#define open host_open
#define close host_close
#define read(fd, p, n) transfer(fd, U(p), U(n), false)
#define write(fd, p, n) transfer(fd, U(p), U(n), true)
#define poll host_poll
#define socket(family, type, protocol) ((int)call(41, U(family), U(type), U(protocol), 0, 0, 0))
#define connect(fd, name, n) ((int)call(42, U(fd), U(name), U(n), 0, 0, 0))
#define accept(fd, name, n) ((int)call(43, U(fd), U(name), U(n), 0, 0, 0))
#define accept4(fd, name, n, flags) ((int)call(288, U(fd), U(name), U(n), U(flags), 0, 0))
#define send(fd, p, n, flags) ((ssize_t)call(44, U(fd), U(p), U(n), U(flags), 0, 0))
#define recv(fd, p, n, flags) ((ssize_t)call(45, U(fd), U(p), U(n), U(flags), 0, 0))
#define sendmsg(fd, m, flags) ((ssize_t)call(46, U(fd), U(m), U(flags), 0, 0, 0))
#define bind(fd, name, n) ((int)call(49, U(fd), U(name), U(n), 0, 0, 0))
#define listen(fd, n) ((int)call(50, U(fd), U(n), 0, 0, 0, 0))
#define setsockopt(fd, level, name, p, n) ((int)call(54, U(fd), U(level), U(name), U(p), U(n), 0))
#define getsockopt(fd, level, name, p, n) ((int)call(55, U(fd), U(level), U(name), U(p), U(n), 0))
#define syscall(number, a, b, c, d, e, f) call(U(number), U(a), U(b), U(c), U(d), U(e), U(f))
/* A child process: runs at once, in this process, and is undone when it ends. */
static int hfail; static jmp_buf child_end; static int child_status, parent_hfail; static struct open_file* parent_files[256];
static int setgroups(size_t n, const void* list) { (void)n; (void)list; return caller_uid ? -1 : 0; }
static int setgid(uint32_t gid) { (void)gid; return caller_uid ? -1 : 0; }
static int setuid(uint32_t uid) { if (caller_uid) return -1; caller_uid = uid; return 0; }
static int unshare(int what) { if (what != CLONE_NEWNET) return -1; caller_namespace = 7; return 0; }
static int child_begin(void) { parent_hfail = hfail; memcpy(parent_files, files, sizeof(files)); caller++; return 0; }
static int child_id(void) { return 101; }
static void child_exit(int code) {
    for (int fd = 0; fd < 256; fd++) if (files[fd] && files[fd] != parent_files[fd]) host_close(fd);
    caller--; caller_uid = 0; caller_namespace = 0; hfail = parent_hfail; child_status = code << 8; longjmp(child_end, 1);
}
#define fork() (setjmp(child_end) ? child_id() : child_begin())
#define _exit child_exit
static int waitpid(int pid, int* status, int options) { (void)options; *status = child_status; return pid; }
static uint64_t ms_now(void) { return now_ns / 1000000; }
#include "hostile.inc"
#undef CHECK

/* ---------- two controllers in range of each other, both driven by this kernel: what must work ---------- */
static uint32_t noisy_seed, reached[3]; static bool noisy;                                                         /* damaged traffic: nothing has to succeed, only to end well */
#define CHECK(t, ...) do { if (!(t) && !noisy) { printf("BT HOST FAIL line=%d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); hfail++; } } while (0)
enum { LE_LINK = 0x50, ACL_LINK = 0x51 };
static struct { int fd; unsigned index; uint8_t address[6]; uint8_t io, auth, key[16]; bool has_key, confirmed; } radio[2];
/* What the program at each controller (bluetoothd) saw and what its user answers. */
static struct { unsigned asked, wants_passkey, failed, lost; bool hint, shown, yes, wrong, done; uint8_t status, key_type, key[16], keys, linked; uint32_t value, passkey; uint16_t op; uint8_t reply, derived, derived_for[6]; } user[2];
static uint8_t user_type;                                                 /* of the pairing: 1 LE, 0 BR/EDR */
static int control = -1; static uint8_t offered_key[16]; static int authenticating = -1; static unsigned air_frames, hangups[2]; static bool private_address;   /* device 1 uses a resolvable private address */
static void (*dishonest)(int c, uint8_t* smp, unsigned n);                 /* changes the pairing messages of a device on their way */
static uint32_t chance_state = 1, noise;                                    /* one packet in `noise` */
static uint32_t chance(uint32_t n) { chance_state ^= chance_state << 13; chance_state ^= chance_state >> 17; chance_state ^= chance_state << 5; return chance_state % n; }
static void air(int c, const uint8_t* e, unsigned n) { uint8_t p[300] = {4}; if (radio[c].fd < 0) return;
    memcpy(p + 1, e, n); if (noise && n > 2 && !chance(noise * 4)) p[3 + chance(n - 2)] = (uint8_t)chance(256);   /* what an event tells comes from the other device too */
    if (write(radio[c].fd, p, n + 1) != (ssize_t)(n + 1) && !noisy) { printf("BT HOST FAIL: event 0x%02x refused: %s\n", e[0], strerror(errno)); hfail++; } }
static void air_complete(int c, unsigned op, const uint8_t* r, unsigned n) { uint8_t e[260] = {0x0E, (uint8_t)(3 + n), 1, (uint8_t)op, (uint8_t)(op >> 8)}; memcpy(e + 5, r, n); air(c, e, 5 + n); }
static void air_encrypted(int c, unsigned handle, uint8_t status) { uint8_t e[6] = {0x08, 4, status, (uint8_t)handle, 0, !status}; air(c, e, 6); }
static bool slow; static int slow_device = -1;                              /* a successful authentication with stored keys is not reported yet */
static void air_authenticated(int c, uint8_t status) { uint8_t e[5] = {0x06, 3, status, ACL_LINK, 0}; authenticating = -1; air(c, e, 5); }
static void air_addressed(int c, uint8_t code, unsigned n, uint8_t first, uint8_t second) { uint8_t e[40] = {code, (uint8_t)n}; memcpy(e + 2, radio[1 - c].address, 6); e[8] = first; e[9] = second; air(c, e, 2 + n); }
static void air_paired(uint8_t status) {
    int a = authenticating;
    for (int c = 0; c < 2; c++) { uint8_t e[9] = {0x36, 7, status}; memcpy(e + 3, radio[1 - c].address, 6); air(c, e, 9); }
    for (int c = 0; c < 2 && !status; c++) {
        uint8_t e[25] = {0x18, 23}; memcpy(e + 2, radio[1 - c].address, 6); for (int i = 0; i < 16; i++) e[8 + i] = (uint8_t)(0x90 + i); e[24] = radio[0].io == 3 || radio[1].io == 3 ? 7 : 8; air(c, e, 25);
    }
    if (a >= 0) air_authenticated(a, status);
}
static void air_command(int c, const uint8_t* b) {
    unsigned op = b[1] | b[2] << 8, h = b[4]; int other = 1 - c; uint8_t r[260] = {0}, s[6] = {0x0F, 4, 0, 1, b[1], b[2]};
    switch (op) {
    case 0x1001: { uint8_t v[9] = {0, 0x0B, 0, 0, 0x0B, 0xF1, 0x05, 0, 0}; air_complete(c, op, v, 9); return; }
    case 0x1003: { uint8_t f[9] = {0, 0xFF, 0xFF, 0x8F, 0xFE, 0xDB, 0xFF, 0x7B, 0x87}; air_complete(c, op, f, 9); return; }
    case 0x1009: memcpy(r + 1, radio[c].address, 6); air_complete(c, op, r, 7); return;
    case 0x1005: { uint8_t v[8] = {0, 0xFD, 0x03, 0x40, 8, 0, 8, 0}; air_complete(c, op, v, 8); return; }
    case 0x2002: { uint8_t v[4] = {0, 0xFB, 0x00, 8}; air_complete(c, op, v, 4); return; }
    case 0x1002: r[21] = 0x10; air_complete(c, op, r, 65); return;
    case 0x1004: r[1] = b[4]; r[2] = 2; air_complete(c, op, r, 11); return;
    case 0x0C14: air_complete(c, op, r, 249); return;
    case 0x2003: case 0x201C: r[1] = 1; air_complete(c, op, r, 9); return;
    case 0x1408: r[1] = b[4]; r[3] = 16; air_complete(c, op, r, 4); return;
    case 0x200D: air(c, s, 6);                                              /* LE Create Connection: the other side is always there */
        for (int i = 0; i < 2; i++) { uint8_t e[21] = {0x3E, 19, 1, 0, LE_LINK, 0, i != c, !i && private_address}; memcpy(e + 8, radio[1 - i].address, 6); e[14] = 0x18; e[18] = 0x48; air(i, e, 21); }
        if (private_address) { struct bt_conn* k = bt_conn_by_handle(bt_dev_by_index((int)radio[1].index), LE_LINK); if (k) k->own_type = 1; }
        return;
    case 0x2019: { air(c, s, 6); memcpy(offered_key, b + 16, 16); uint8_t e[15] = {0x3E, 13, 5, LE_LINK, 0}; memcpy(e + 5, b + 6, 10); air(other, e, 15); return; }
    case 0x201A: r[1] = b[4]; air_complete(c, op, r, 3); if (memcmp(b + 6, offered_key, 16)) { air_encrypted(other, LE_LINK, 0x3D); return; } air_encrypted(c, LE_LINK, 0); air_encrypted(other, LE_LINK, 0); return;
    case 0x201B: r[1] = b[4]; air_complete(c, op, r, 3); air_encrypted(other, LE_LINK, 0x06); return;
    case 0x0406: hangups[c]++; air(c, s, 6); for (int i = 0; i < 2; i++) { uint8_t e[6] = {0x05, 4, 0, (uint8_t)h, 0, i == c ? 0x16 : b[6]}; air(i, e, 6); } if (h == ACL_LINK) authenticating = -1; return;
    case 0x0405: { air(c, s, 6); uint8_t e[12] = {0x04, 10}; memcpy(e + 2, radio[c].address, 6); e[11] = 1; air(other, e, 12); return; }
    case 0x0409: air(c, s, 6); for (int i = 0; i < 2; i++) { uint8_t e[13] = {0x03, 11, 0, ACL_LINK, 0}; memcpy(e + 5, radio[1 - i].address, 6); e[11] = 1; air(i, e, 13); } return;
    case 0x0411: air(c, s, 6); authenticating = c; radio[0].has_key = radio[1].has_key = radio[0].confirmed = radio[1].confirmed = false; air_addressed(c, 0x17, 6, 0, 0); return;   /* link key? */
    case 0x040B: memcpy(r + 1, b + 4, 6); air_complete(c, op, r, 7); memcpy(radio[c].key, b + 10, 16); radio[c].has_key = true;
        if (c == authenticating) air_addressed(other, 0x17, 6, 0, 0); else if (authenticating >= 0) { if (slow) slow_device = other; else air_authenticated(other, memcmp(radio[0].key, radio[1].key, 16) ? 0x05 : 0); }
        return;
    case 0x040C: memcpy(r + 1, b + 4, 6); air_complete(c, op, r, 7); if (c == authenticating) air_addressed(c, 0x31, 6, 0, 0); else if (authenticating >= 0) air_authenticated(other, 0x06); return;
    case 0x042B: memcpy(r + 1, b + 4, 6); air_complete(c, op, r, 7); radio[c].io = b[10]; radio[c].auth = b[12];
        { uint8_t e[11] = {0x32, 9}; memcpy(e + 2, radio[c].address, 6); e[8] = b[10]; e[9] = 0; e[10] = b[12]; air(other, e, 11); }
        if (c == authenticating) air_addressed(other, 0x31, 6, 0, 0);
        else for (int i = 0; i < 2; i++) air_addressed(i, 0x33, 10, 0x40, 0xE2);
        return;
    case 0x042C: memcpy(r + 1, b + 4, 6); air_complete(c, op, r, 7); radio[c].confirmed = true; if (radio[other].confirmed) air_paired(0); return;
    case 0x042D: case 0x0434: memcpy(r + 1, b + 4, 6); air_complete(c, op, r, 7); air_paired(0x05); return;
    case 0x0413: air(c, s, 6); for (int i = 0; i < 2; i++) air_encrypted(i, ACL_LINK, 0); return;
    case 0x0401: case 0x0419: case 0x041B: case 0x2013: case 0x2016: case 0x0415: case 0x0416: air(c, s, 6); return;
    default: air_complete(c, op, r, 1);
    }
}
/* What bad reception and bad devices do to a packet: bytes changed, a piece missing, twice, not at all. */
static void seal(uint8_t* f, ssize_t n) {                                   /* the check sequence of an RFCOMM frame: right again */
    if (n < 4) return;
    uint8_t fcs = 0xFF; for (int i = 0; i < ((f[1] & 0xEF) == 0xEF ? 2 : 3); i++) { fcs ^= f[i]; for (int k = 0; k < 8; k++) fcs = (uint8_t)(fcs & 1 ? fcs >> 1 ^ 0xE0 : fcs >> 1); }
    f[n - 1] = (uint8_t)~fcs;
}
static ssize_t damage(uint8_t* b, ssize_t n) {                              /* H:4 ACL packet; the controller's own length stays right */
    static const uint16_t values[10] = {0, 1, 2, 3, 4, 0x7F, 0x80, 0xFF, 0x40, 0x7FFF};
    switch (chance(6)) {
    case 0: for (uint32_t i = chance(4) + 1; i-- && n > 5;) b[5 + chance((uint32_t)n - 5)] = (uint8_t)chance(256); break;
    case 1: if (n > 9) b[9 + chance((uint32_t)(n - 9 < 12 ? n - 9 : 12))] = (uint8_t)values[chance(10)]; break;
    case 2: if (n > 11) { uint32_t at = 9 + chance((uint32_t)(n - 10 < 24 ? n - 10 : 24)); uint16_t v = chance(3) ? values[chance(10)] : (uint16_t)(0 - chance(8)); b[at] = (uint8_t)v; b[at + 1] = (uint8_t)(v >> 8); } break;
    case 3: if (n > 9) { n = 9 + (ssize_t)chance((uint32_t)n - 8); b[5] = (uint8_t)(n - 9); b[6] = (uint8_t)((n - 9) >> 8); } break;   /* shorter, a whole frame again */
    case 4: if (n < 700) { uint32_t more = chance(300); for (uint32_t i = 0; i < more; i++) b[n + i] = (uint8_t)chance(256); n += more; b[5] = (uint8_t)(n - 9); b[6] = (uint8_t)((n - 9) >> 8); } break;
    default: if (n > 5) n = 5 + (ssize_t)chance((uint32_t)n - 5);           /* cut off: the frame says more than there is */
    }
    if (n > 12 && b[7] >= 0x40 && chance(2)) seal(b + 9, n - 9);
    b[3] = (uint8_t)(n - 5); b[4] = (uint8_t)((n - 5) >> 8); return n;
}
static bool manage(int c, unsigned op, const void* data, unsigned n) { uint8_t m[80] = {(uint8_t)op, (uint8_t)(op >> 8), (uint8_t)radio[c].index, 0, (uint8_t)n, 0}; memcpy(m + 6, data, n); return write(control, m, 6 + n) == (ssize_t)(6 + n); }
static void users(void) {                                                   /* bluetoothd and the person in front of each device */
    uint8_t m[400]; struct pollfd p = {control, POLLIN, 0};
    while (poll(&p, 1, 0) == 1) {
        ssize_t n = read(control, m, sizeof(m)); if (n < 6) return;
        int c = (m[2] | m[3] << 8) == (int)radio[1].index; const uint8_t* d = m + 6; uint8_t answer[11] = {0};
        switch (m[0] | m[1] << 8) {
        case 0x0001: case 0x0002: if ((d[0] | d[1] << 8) == 0x0019) { user[c].done = true; user[c].status = d[2]; } else { user[c].op = (uint16_t)(d[0] | d[1] << 8); user[c].reply = d[2]; } break;
        case 0x0009: if (user_type) { user[c].derived = d[8]; memcpy(user[c].derived_for, d + 1, 6); break; } user[c].keys++; user[c].key_type = d[8]; memcpy(user[c].key, d + 9, 16); break;
        case 0x000A: user[c].keys++; user[c].key_type = d[8]; memcpy(user[c].key, d + 21, 16); break;
        case 0x000B: user[c].linked++; break;
        case 0x000C: user[c].lost++; break;
        case 0x000F: user[c].asked++; user[c].hint = d[7]; user[c].value = bt_get32(d + 8); memcpy(answer, d, 7); manage(c, user[c].yes ? 0x001C : 0x001D, answer, 7); break;
        case 0x0010: user[c].wants_passkey++; break;
        case 0x0011: user[c].failed++; break;
        case 0x0017: user[c].shown = true; user[c].passkey = bt_get32(d + 7); break;
        }
    }
    for (int c = 0; c < 2; c++) if (user[c].wants_passkey && user[1 - c].shown) {   /* typed off the other device's display */
        uint8_t answer[11] = {0}; memcpy(answer, radio[1 - c].address, 6); answer[6] = 1; bt_put32(answer + 7, user[1 - c].passkey ^ user[c].wrong); user[c].wants_passkey = 0; manage(c, 0x001E, answer, 11);
    }
}
static void on_air(int ms) {
    for (uint64_t end = ms_now() + (uint64_t)ms;;) {
        bool any = false;
        for (int c = 0; c < 2; c++) for (struct pollfd p = {radio[c].fd, POLLIN, 0}; p.fd >= 0 && poll(&p, 1, 0) == 1;) {
            uint8_t b[1100]; ssize_t n = read(radio[c].fd, b, sizeof(b)); if (n <= 0) break;
            any = true; if (b[0] == 1) { if (verbose) printf("[air] %d command %04x\n", c, b[1] | b[2] << 8); air_command(c, b); continue; } if (b[0] != 2) continue;
            uint8_t done[7] = {0x13, 5, 1, b[1], (uint8_t)(b[2] & 0x0F), 1, 0}; air(c, done, 7); air_frames++;
            if (dishonest && n > 9 && b[7] == 6 && !b[8]) dishonest(c, b + 9, (unsigned)n - 9);
            if (!(b[2] & 0x30)) b[2] |= 0x20;                               /* first fragment: another flag in the other direction */
            if (noise && !chance(noise)) { uint32_t copies = chance(2) ? 1 : chance(5); if (chance(3)) n = damage(b, n); if (!copies) continue; while (--copies) (void)!write(radio[1 - c].fd, b, (size_t)n); }
            if (write(radio[1 - c].fd, b, (size_t)n) != n && !noisy) { printf("BT HOST FAIL: ACL frame of %d bytes refused: %s\n", (int)n, strerror(errno)); hfail++; }
        }
        users(); if (any) continue;
        if (ms_now() >= end) return;
        pass(step_ns);
    }
}
static bool managed(int c, unsigned op, const void* data, unsigned n) {
    user[c].op = 0; if (!manage(c, op, data, n)) return false;
    for (int i = 0; i < 200 && user[c].op != op; i++) on_air(5);
    return user[c].op == op && !user[c].reply;
}
static void forget(void) {                                                  /* both sides remove the other one */
    for (int c = 0; c < 2; c++) for (uint8_t type = 0; type < 3; type++) { uint8_t q[8]; memcpy(q, radio[1 - c].address, 6); q[6] = type; q[7] = 1; managed(c, 0x001B, q, 8); }
    on_air(3000);
}
static void pair(uint8_t type, uint8_t io0, uint8_t io1, bool yes0, bool yes1) {   /* started by the user of device 0 */
    memset(user, 0, sizeof(user)); user_type = type; user[0].yes = yes0; user[1].yes = yes1;
    CHECK(managed(0, 0x0018, &io0, 1) && managed(1, 0x0018, &io1, 1), "capabilities set");
    uint8_t q[8]; memcpy(q, radio[1].address, 6); q[6] = type + (type && private_address); q[7] = io0; CHECK(manage(0, 0x0019, q, 8), "Pair Device"); for (int i = 0; i < 400 && !user[0].done; i++) on_air(100);
    on_air(500);
}
static const char* told(void) {
    static char s[200]; snprintf(s, sizeof(s), "status %u, asked %u/%u, hint %u/%u, keys %u/%u of type %u/%u, failed %u/%u", user[0].status, user[0].asked, user[1].asked, user[0].hint, user[1].hint,
                                 user[0].keys, user[1].keys, user[0].key_type, user[1].key_type, user[0].failed, user[1].failed); return s;
}
static bool bonded_as(uint8_t type) { return user[0].done && !user[0].status && user[0].keys && user[1].keys && user[0].key_type == type && user[1].key_type == type && !memcmp(user[0].key, user[1].key, 16); }
static bool refused(void) { return user[0].done && user[0].status && !user[0].keys && !user[1].keys; }
/* A connection between the two over one of the socket types; the pairing must exist when the level asks for it. */
struct pair_of { int listener, client, server; };
static int client_level;                                                    /* 0: as the listener */
static struct pair_of start_pair(bool rfcomm, bool le, unsigned number, int level) {
    struct pair_of p = {-1, -1, -1}; int type = (rfcomm ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_NONBLOCK | SOCK_CLOEXEC;
    struct sockaddr_rc rc[2] = {{.family = 31}, {.family = 31, .channel = (uint8_t)number}}; struct sockaddr_l2 l2[2] = {{.family = 31, .type = le}, {.family = 31, .psm = (uint16_t)number, .type = le}};
    for (int c = 0; c < 2; c++) { memcpy(rc[c].bdaddr, radio[c].address, 6); memcpy(l2[c].bdaddr, radio[c].address, 6); }
    const void *from = rfcomm ? (void*)&rc[0] : (void*)&l2[0], *to = rfcomm ? (void*)&rc[1] : (void*)&l2[1]; unsigned n = rfcomm ? sizeof(rc[0]) : sizeof(l2[0]);
    p.listener = socket(31, type, rfcomm ? 3 : 0); p.client = socket(31, type, rfcomm ? 3 : 0);
    if (noisy) for (int i = 0; i < 2; i++) {                                /* another mode (credits, enhanced credits), BT_DEFER_SETUP */
        uint8_t mode = (uint8_t)chance(5); uint32_t yes = 1; if (!rfcomm && mode > 2) (void)!setsockopt(i ? p.client : p.listener, 274, 15, &mode, 1);
        if (!chance(5)) (void)!setsockopt(i ? p.client : p.listener, 274, 7, &yes, 4);
    }
    CHECK(!bind(p.listener, to, n) && !set_security(p.listener, level) && !listen(p.listener, 2), "listener: %s", strerror(errno));
    CHECK(!bind(p.client, from, n) && !set_security(p.client, client_level ? client_level : level) && connect(p.client, to, n) < 0 && errno == EINPROGRESS, "connect: %s", strerror(errno));
    return p;
}
static void finish_pair(struct pair_of* p) {
    for (int i = 0; i < 100; i++) {
        on_air(100); struct pollfd w = {p->client, POLLOUT, 0}; if (p->server < 0) p->server = accept4(p->listener, NULL, NULL, SOCK_NONBLOCK);
        if (poll(&w, 1, 0) == 1 && (p->server >= 0 || w.revents & 24)) break;
    }
}
static struct pair_of connect_pair(bool rfcomm, bool le, unsigned number, int level) { struct pair_of p = start_pair(rfcomm, le, number, level); finish_pair(&p); return p; }
static int level_of(int fd) { uint8_t v[2] = {0, 0}; socklen_t n = 2; return getsockopt(fd, 274, 4, v, &n) ? -1 : v[0]; }
static void close_pair(struct pair_of p) { if (p.client >= 0) close(p.client); if (p.server >= 0) close(p.server); close(p.listener); on_air(500); }
static uint8_t stream_byte(uint64_t at) { return (uint8_t)(at * 131 + (at >> 8) * 7 + (at >> 16)); }
static void transfer_check(const char* what, int from, int to, uint64_t total, unsigned piece, unsigned rest) {   /* rest: the reader is away that many rounds */
    uint64_t sent = 0, got = 0; unsigned wrong = 0, idle = 0; uint8_t b[2048];
    for (unsigned round = 0; got < total && idle < 400; round++) {
        uint64_t before = sent + got;
        while (sent < total) { unsigned n = total - sent < piece ? (unsigned)(total - sent) : piece; for (unsigned i = 0; i < n; i++) b[i] = stream_byte(sent + i); ssize_t k = send(from, b, n, 0); if (k <= 0) break; sent += (uint64_t)k; }
        on_air(2);
        if (round >= rest) for (ssize_t k; (k = recv(to, b, sizeof(b), 0)) > 0; got += (uint64_t)k) for (ssize_t i = 0; i < k; i++) wrong += b[i] != stream_byte(got + (uint64_t)i);
        idle = sent + got == before && round >= rest ? idle + 1 : 0;
    }
    reached[2] += (uint32_t)got; CHECK(got == total && !wrong, "%s: %llu of %llu bytes arrived, %u wrong", what, (unsigned long long)got, (unsigned long long)total, wrong);
}
static void switch_on(int c, const uint8_t* address) {
    uint8_t create[2] = {0xFF, 0}, reply[4] = {0}, on = 1; memcpy(radio[c].address, address, 6); radio[c].fd = open("/dev/vhci", O_RDWR | O_NONBLOCK);
    CHECK(radio[c].fd >= 0 && write(radio[c].fd, create, 2) == 2 && read(radio[c].fd, reply, 4) == 4, "controller %d", c); radio[c].index = reply[2]; on_air(300);
    static const uint16_t settings[6] = {0x000B, 0x000D, 0x002D, 0x0009, 0x0007, 0x0005};   /* SSP, LE, secure connections, bondable, connectable, power */
    for (int i = 0; i < 6; i++) CHECK(managed(c, settings[i], &on, 1), "device %d: setting 0x%04x", c, settings[i]);
}
static void switch_off(int c) { uint8_t off = 0; CHECK(managed(c, 0x0005, &off, 1), "device %d off", c); close(radio[c].fd); radio[c].fd = -1; }
/* ---------- a device that does not tell the truth ---------- */
static uint8_t seen_nonce[2][16], claimed[7]; static unsigned nonces;
static void note_nonce(int c, uint8_t* smp, unsigned n) { if (!c && smp[0] == 0x04 && n == 17 && nonces < 2) memcpy(seen_nonce[nonces++], smp + 1, 16); }
static void tell(uint8_t code, const uint8_t* data, unsigned n) { uint8_t p[40] = {2, LE_LINK, 0x20, (uint8_t)(n + 5), 0, (uint8_t)(n + 1), 0, 6, 0, code}; memcpy(p + 10, data, n); CHECK(write(radio[0].fd, p, 10 + n) == (ssize_t)(10 + n), "message 0x%02x", code); }
static void names_identity(int c, uint8_t* smp, unsigned n) {               /* device 1 has a private address and says who it is: `claimed` */
    static const uint8_t irk[16] = {0x21, 0x22, 0x23}; if (!c) return;
    if (smp[0] == 0x02 && n == 7) smp[6] |= 0x02;                           /* Pairing Response: an identity follows ... */
    if (smp[0] == 0x0A) { tell(0x08, irk, 16); tell(0x09, claimed, 7); }    /* ... before its signing key */
}
static void mirrored_key(int c, uint8_t* smp, unsigned n) {                 /* device 1 answers with the key it got, the point mirrored: the same X, another Y */
    static uint8_t key[64]; static const uint8_t prime[32] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, [24] = 1, [28] = 255, 255, 255, 255}; if (smp[0] != 0x0C || n != 65) return;
    if (!c) { memcpy(key, smp + 1, 64); return; }
    memcpy(smp + 1, key, 32); int borrow = 0; for (int i = 0; i < 32; i++) { int v = prime[i] - key[32 + i] - borrow; borrow = v < 0; smp[33 + i] = (uint8_t)v; }
}
static void liars(void) {
    uint8_t third[6] = {0x33, 0x00, 0x00, 0x03, 0xAA, 0x00}, zero[16] = {0}, q[8]; memcpy(q, radio[1].address, 6); q[6] = 1; q[7] = 1;
    dishonest = note_nonce; pair(1, 1, 1, true, true); forget(); pair(1, 1, 1, true, true); forget();
    CHECK(nonces == 2 && memcmp(seen_nonce[0], zero, 16) && memcmp(seen_nonce[0], seen_nonce[1], 16), "every pairing uses a new random number");
    uint8_t keys[28] = {0, 1, 0}; memcpy(keys + 3, third, 6); keys[10] = 8; memset(keys + 11, 0x77, 16); CHECK(managed(0, 0x0012, keys, sizeof(keys)), "the BR/EDR key of a third device");
    static const uint8_t hidden[6] = {0x02, 0x00, 0x01, 0x01, 0xAA, 0x45}; uint8_t home[6], none[2] = {0, 0}, own[7] = {0, 0x44, 0x00, 0x00, 0x04, 0xAA, 0x00}; memcpy(home, radio[1].address, 6);
    switch_off(1); switch_on(1, hidden); private_address = true; CHECK(managed(0, 0x0030, none, 2), "identities are asked for"); dishonest = names_identity;
    memcpy(claimed, own, 7); pair(1, 3, 1, true, true); CHECK(bonded_as(2) && user[0].derived == 7 && !memcmp(user[0].derived_for, own + 1, 6), "a device with a private address tells its own: %s, derived %u", told(), user[0].derived); forget();
    claimed[0] = 0; memcpy(claimed + 1, third, 6); pair(1, 3, 1, true, true); CHECK(user[0].done && !user[0].derived, "it says that it is a device we have a BR/EDR key of: %s, derived %u", told(), user[0].derived); forget();
    dishonest = NULL; private_address = false; switch_off(1); switch_on(1, home);
    dishonest = mirrored_key; pair(1, 1, 1, true, true); dishonest = NULL; CHECK(refused() && !user[0].asked, "our own public key, mirrored, comes back: %s", told()); forget();
    CHECK(managed(0, 0x0026, q, 7), "device blocked"); unsigned before = hangups[0];
    uint8_t le[21] = {0x3E, 19, 0x01, 0, LE_LINK, 0x00, 1, 0}; memcpy(le + 8, radio[1].address, 6); le[14] = 0x18; le[18] = 0x48; air(0, le, 21); on_air(300);
    CHECK(hangups[0] == before + 1, "a blocked LE device connects: the link is ended"); CHECK(managed(0, 0x0027, q, 7), "device not blocked"); on_air(300);
    pair(0, 3, 1, true, true); CHECK(bonded_as(7), "BR/EDR bond without comparison: %s", told()); on_air(8000); client_level = 1; slow = true;
    struct pair_of weak = start_pair(false, false, 0x1001, 2); on_air(300); CHECK(slow_device == 1, "the service of level MEDIUM has the link authenticated"); slow = false;
    struct pair_of strong = start_pair(false, false, 0x1003, 3), serial = start_pair(true, false, 9, 3); on_air(300); air_authenticated(slow_device, 0);   /* the others came before it was finished */
    finish_pair(&weak); finish_pair(&strong); finish_pair(&serial); client_level = 0;
    CHECK(weak.server >= 0 && level_of(weak.server) == 2 && strong.server < 0 && serial.server < 0, "a link of level MEDIUM reaches the service of that level (%d), not those of level HIGH (%d, %d)", weak.server, strong.server, serial.server);
    close_pair(serial); close_pair(strong); close_pair(weak); forget();
}
static int legitimate(void) {
    hfail = 0; printf("BT HOST: two devices in range of each other\n"); struct { uint16_t f, d, c; } a = {31, 0xFFFF, 3}; uint8_t off = 0;
    control = socket(31, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, 1); CHECK(control >= 0 && !bind(control, &a, 6), "control socket");
    radio[0].fd = radio[1].fd = -1; radio[1].index = 0xFF;
    for (int c = 0; c < 2; c++) { static const uint8_t address[2][6] = {{0x01, 0x00, 0x00, 0x01, 0xAA, 0x00}, {0x02, 0x00, 0x01, 0x01, 0xAA, 0x00}}; switch_on(c, address[c]); }
    for (uint8_t type = 1; type < 2; type--) {                              /* 1: LE (pairing in bt_smp.c), 0: BR/EDR (pairing in the controllers) */
        const char* name = type ? "LE" : "BR/EDR"; uint8_t strong = type ? 3 : 8, weak = type ? 2 : 7;
        pair(type, 1, 1, true, true); CHECK(bonded_as(strong) && user[0].asked == 1 && user[1].asked == 1 && !user[0].hint && !user[1].hint && user[0].value == user[1].value, "%s, both compare a number: %s", name, told());
        struct pair_of p = type ? connect_pair(false, true, 0x0081, 3) : connect_pair(true, false, 9, 3);
        CHECK(p.server >= 0 && level_of(p.client) >= 3 && level_of(p.server) >= 3, "%s channel of level HIGH after it: %d, %d", name, level_of(p.client), level_of(p.server));
        close_pair(p); on_air(8000); unsigned links = user[0].linked;       /* the link ends; the next one uses the stored key */
        p = type ? connect_pair(false, true, 0x0081, 3) : connect_pair(true, false, 9, 3);
        CHECK(user[0].lost && user[0].linked > links && p.server >= 0 && level_of(p.client) >= 3 && user[0].asked == 1 && user[1].asked == 1, "%s: new link with the stored key: level %d, links %u, lost %u, asked %u/%u", name, level_of(p.client), user[0].linked, user[0].lost, user[0].asked, user[1].asked);
        if (type) { transfer_check("LE channel", p.client, p.server, 300000, 500, 0); transfer_check("LE channel, back, the reader comes late", p.server, p.client, 300000, 100, 300); }
        else { transfer_check("RFCOMM", p.client, p.server, 300000, 900, 0); transfer_check("RFCOMM, back, the reader comes late", p.server, p.client, 300000, 100, 300); }
        close_pair(p); on_air(8000);
        pair(type, 3, 1, true, false); CHECK(user[0].done && !user[0].keys && !user[1].keys, "%s: a weaker pairing does not replace the bond without the other user: %s", name, told()); on_air(8000);
        p = type ? connect_pair(false, true, 0x0081, 3) : connect_pair(true, false, 9, 3); CHECK(p.server >= 0 && level_of(p.client) >= 3, "%s: the bond is still good: level %d", name, level_of(p.client)); close_pair(p); forget();
        pair(type, 1, 1, true, false); CHECK(refused() && user[1].asked == 1, "%s, the other user says no: %s", name, told()); forget();
        pair(type, 1, 1, false, true); CHECK(refused() && user[0].asked == 1, "%s, our user says no: %s", name, told()); forget();
        pair(type, 3, 1, true, true); CHECK(bonded_as(weak) && !user[0].asked && user[1].asked == 1 && user[1].hint, "%s, a device without display starts: only the other user is asked: %s", name, told());
        p = type ? connect_pair(false, true, 0x0081, 2) : connect_pair(false, false, 0x1001, 2); CHECK(p.server >= 0 && level_of(p.client) == 2 && level_of(p.server) == 2, "%s channel of level MEDIUM: %d, %d", name, level_of(p.client), level_of(p.server));
        if (!type) transfer_check("L2CAP", p.client, p.server, 100000, 600, 0);
        close_pair(p); forget();
        pair(type, 3, 1, true, false); CHECK(refused() && user[1].asked == 1, "%s, a device without display starts, the other user says no: %s", name, told()); forget();
        pair(type, 1, 3, true, true); CHECK(bonded_as(weak) && !user[1].asked, "%s, pairing with a device without display: %s", name, told()); forget();
    }
    pair(0, 3, 1, true, true); forget(); client_level = 3;                  /* HIGH, asked for on a device that cannot compare numbers (BlueZ's l2cap-tester: "SSP - Success 2") */
    struct pair_of own = connect_pair(false, false, 0x1001, 1); client_level = 0;
    CHECK(own.server >= 0 && level_of(own.client) == 2, "our program gets what such a device can have, and BT_SECURITY says so: %d", level_of(own.client));
    CHECK(!set_security(own.client, 3), "asked for again on the open socket"); on_air(1000); transfer_check("L2CAP on a device without display", own.client, own.server, 20000, 600, 0); close_pair(own); forget();
    pair(0, 1, 3, true, true); client_level = 1; own = connect_pair(false, false, 0x1003, 3); client_level = 0; CHECK(own.server < 0, "its service of level HIGH is not reached with such a key"); close_pair(own); forget();
    pair(1, 2, 0, true, true); CHECK(bonded_as(3) && user[1].shown, "LE, a passkey is typed: %s", told()); forget();
    memset(user, 0, sizeof(user)); { uint8_t q[8]; memcpy(q, radio[1].address, 6); q[6] = 1; q[7] = 2; user[0].wrong = true; manage(0, 0x0019, q, 8); on_air(5000); } CHECK(refused() && user[1].shown, "LE, a wrong passkey: %s", told()); forget();
    liars();
    for (int c = 0; c < 2; c++) CHECK(managed(c, 0x002D, &off, 1), "secure connections off");
    pair(1, 1, 1, true, true); CHECK(bonded_as(0) || (user[0].done && !user[0].status && user[0].keys == 2 && user[1].keys == 2 && !user[0].key_type && !user[1].key_type), "LE, legacy pairing: %s", told());
    CHECK(user[1].asked == 1 && user[1].hint, "LE, legacy pairing is not compared, the other user is asked: %s", told());
    struct pair_of p = connect_pair(false, true, 0x0081, 2); CHECK(p.server >= 0 && level_of(p.client) == 2, "LE channel after a legacy pairing: %d", level_of(p.client)); close_pair(p); on_air(8000);
    p = connect_pair(false, true, 0x0081, 2); CHECK(p.server >= 0 && level_of(p.client) == 2, "LE channel on a new link with the legacy key: %d", level_of(p.client)); close_pair(p); forget();
    pair(1, 2, 0, true, true); CHECK(user[0].done && !user[0].status && user[0].key_type == 1 && user[1].key_type == 1 && user[1].shown, "LE, legacy pairing with a passkey: %s", told()); forget();
    switch_off(0); switch_off(1);
    close(control); printf("BT HOST: two devices %s, %u frames on the air\n", hfail ? "FAILED" : "PASSED", air_frames); return hfail != 0;
}

/* The same devices and services on a bad line: any order of what programs do, damaged packets. Everything must come back at the end. */
static bool bad_line(uint32_t seed) {
    noisy_seed = seed; chance_state = seed * 2654435761U | 1; noisy = true; noise = 0; hfail = 0; struct { uint16_t f, d, c; } a = {31, 0xFFFF, 3}; static const uint8_t address[2][6] = {{0x01, 0, 0, 1, 0xAA, 0}, {0x02, 0, 1, 1, 0xAA, 0}};
    control = socket(31, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, 1); (void)!bind(control, &a, 6); radio[0].fd = radio[1].fd = -1; radio[1].index = 0xFF; slow_device = -1; authenticating = -1;
    for (int c = 0; c < 2; c++) switch_on(c, address[c]);
    noise = (uint32_t[]){4, 12, 40, 200}[chance(4)]; struct pair_of open[4]; for (int i = 0; i < 4; i++) open[i] = (struct pair_of){-1, -1, -1};
    for (uint32_t step = 0; step < 14; step++) {
        struct pair_of* p = &open[chance(4)]; bool le = chance(2); int level = (int)chance(4);
        switch (chance(8)) {
        case 0: case 1: pair(le, (uint8_t)chance(5), (uint8_t)chance(5), chance(4), chance(4)); user[0].wrong = !chance(4); reached[0] += user[0].keys && user[1].keys; break;
        case 2: case 3: case 4:
            if (p->listener >= 0) close_pair(*p);
            client_level = (int)chance(4); *p = start_pair(!le && chance(2), le, le ? 0x0081 + chance(2) : chance(2) ? 0x1001 : 9, level); client_level = 0;
            if (chance(3)) finish_pair(p);
            reached[1] += p->server >= 0;
            break;
        case 5: if (p->client >= 0) { int to = p->server >= 0 ? p->server : p->client; transfer_check("", chance(2) ? p->client : to, chance(2) ? to : p->client, 1 + chance(20000), 1 + chance(1200), chance(20)); } break;
        case 6: if (p->client >= 0) set_security(chance(2) || p->server < 0 ? p->client : p->server, 1 + (int)chance(4)); on_air(200); break;
        default: if (p->listener >= 0) { close_pair(*p); *p = (struct pair_of){-1, -1, -1}; } else if (chance(2)) forget(); break;
        }
    }
    for (int i = 0; i < 4; i++) if (open[i].listener >= 0) close_pair(open[i]);
    noise = 0; for (int c = 0; c < 2; c++) switch_off(c);
    close(control); noisy = false;
    for (unsigned i = 0; i < 200000 && (bluetooth_live_objects() || blocks != 1); i++) pass(step_ns);
    if (bluetooth_live_objects() || blocks != 1) { printf("BT HOST FAIL: bad line %u: %u objects, %u blocks of memory left\n", seed, bluetooth_live_objects(), blocks); for (struct block* b = all_blocks; b; b = b->next) if (b->next) { printf(" %u bytes made by\n", (unsigned)b->bytes); print_places(b->made_by, 8); } return false; }
    return true;
}
static int32_t crashed(void* pointers) {                                    /* says where in the kernel's source it happened */
    uint32_t code = **(uint32_t**)pointers; if (code != 0xC0000005U && code != 0xC000001DU && code != 0x80000003U) return 0;
    if (noisy) printf("BT HOST: bad line %u\n", noisy_seed);
    printf("BT HOST: exception 0x%x after %u ACL frames and %u commands of the kernel\n", code, host_acl_count, host_cmd_count);
    void* trace[40]; print_places(trace, RtlCaptureStackBackTrace(0, 40, trace, NULL));
    fflush(stdout); _Exit(4);
}
int main(int argc, char** argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v"); AddVectoredExceptionHandler(1, crashed);
    snprintf(folder, sizeof(folder), "%s", argv[0]); for (size_t n = strlen(folder); n && folder[n] != '/' && folder[n] != '\\'; n--) folder[n] = 0;
    bluetooth_init(); uint32_t first = 1, count = 200; int result = 0;
    if (argc > 3 && !strcmp(argv[1], "line")) { first = (uint32_t)atoi(argv[2]); count = (uint32_t)atoi(argv[3]); } else { result = hostile(); result |= legitimate(); }
    reached[2] = 0; for (uint32_t i = 0; i < count; i++) result |= !bad_line(first + i);
    printf("BT HOST: %u bad lines: %u pairings, %u connections, %u KiB got through\n", count, reached[0], reached[1], reached[2] >> 10);
    for (unsigned i = 0; i < 200000 && (bluetooth_live_objects() || blocks != 1); i++) pass(step_ns);   /* links and pairings that end by a time limit */
    if (bluetooth_live_objects()) { printf("BT HOST: %u objects left after the last socket was closed\n", bluetooth_live_objects()); result = 1; }
    if (blocks != 1) { printf("BT HOST: %u blocks of memory (%llu bytes) left, expected the worker's stack\n", blocks, (unsigned long long)block_bytes); result = 1; }
    printf("BT HOST %s: %u commands of the kernel answered, %llu objects made, at most %llu KiB at a time, %llu s of simulated time\n", result ? "FAILED" : "PASSED", host_cmd_count,
           (unsigned long long)blocks_ever, (unsigned long long)(block_peak >> 10), (unsigned long long)(now_ns / 1000000000));
    return result;
}
