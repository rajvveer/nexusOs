/* The kernel's Bluetooth stack (arch/x86_64/bluetooth.c and bt_*.c, unchanged) on the build PC, without a VM. This file is
 * the kernel around it - memory, descriptors, clock, credentials, the worker's stack - and runs the hostile peer and the
 * program without rights of arch/x86_64/bluez_user.c against it: tests/test_bt_host.py cuts them out of that program
 * (hostile.inc), so the VM campaign (tests/test_x64_bluez.py) and this test check the same cases.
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

/* ---------- memory ---------- */
#define PAGE 4096ULL
struct block { uint64_t magic, bytes, total; };                            /* first page of a reservation; the object follows, its end at the guard page */
static unsigned blocks; static uint64_t block_bytes, block_peak, blocks_ever;
uint64_t arena_alloc(uint64_t bytes) {
    uint64_t data = (bytes + PAGE - 1) & ~(PAGE - 1), total = PAGE + data + PAGE;
    struct block* b = VirtualAlloc(NULL, total, 0x2000, 1);                /* reserve */
    if (!b || !VirtualAlloc(b, PAGE + data, 0x1000, 4)) return 0;          /* commit: zeroed, as the kernel's pages */
    *b = (struct block){0x626C6F636BULL, bytes, total}; blocks++; blocks_ever++; block_bytes += bytes; if (block_bytes > block_peak) block_peak = block_bytes;
    return (uint64_t)b + PAGE + data - ((bytes + 15) & ~15ULL);
}
void arena_free(uint64_t address, uint64_t bytes) {
    struct block* b = (void*)(address & ~0xFFFFULL);                       /* reservations begin at 64 KiB; a released one faults here */
    if (b->magic != 0x626C6F636BULL || b->bytes != bytes) give_up("an object is released with another size than it was made with");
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

static char folder[400];                                                    /* of this program: its symbols are there */
static int32_t crashed(void* pointers) {                                    /* says where in the kernel's source it happened */
    uint32_t code = **(uint32_t**)pointers; if (code != 0xC0000005U && code != 0xC000001DU && code != 0x80000003U) return 0;
    printf("BT HOST: exception 0x%x after %u ACL frames and %u commands of the kernel\n", code, host_acl_count, host_cmd_count);
    void *trace[40], *self = (void*)(int64_t)-1; unsigned n = RtlCaptureStackBackTrace(0, 40, trace, NULL); SymSetOptions(0x12); SymInitialize(self, folder, 1);
    for (unsigned i = 0; i < n; i++) {
        struct { uint32_t size, type; uint64_t reserved[2]; uint32_t index, bytes; uint64_t base; uint32_t flags; uint64_t value, address; uint32_t reg, scope, tag, length, capacity; char name[200]; } symbol = {.size = 88, .capacity = 199};
        struct { uint32_t size; void* key; uint32_t number; const char* file; uint64_t address; } line = {.size = 40}; uint64_t offset; uint32_t column;
        if (SymFromAddr(self, U(trace[i]) - 1, &offset, &symbol) && SymGetLineFromAddr64(self, U(trace[i]) - 1, &column, &line)) printf("  %s  %s:%u\n", symbol.name, line.file, line.number);
    }
    fflush(stdout); _Exit(4);
}
int main(int argc, char** argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v"); AddVectoredExceptionHandler(1, crashed);
    snprintf(folder, sizeof(folder), "%s", argv[0]); for (size_t n = strlen(folder); n && folder[n] != '/' && folder[n] != '\\'; n--) folder[n] = 0;
    bluetooth_init();
    int result = hostile();
    for (unsigned i = 0; i < 200000 && bluetooth_live_objects(); i++) pass(step_ns);   /* links and pairings that end by a time limit */
    if (bluetooth_live_objects()) { printf("BT HOST: %u objects left after the last socket was closed\n", bluetooth_live_objects()); result = 1; }
    if (blocks != 1) { printf("BT HOST: %u blocks of memory (%llu bytes) left, expected the worker's stack\n", blocks, (unsigned long long)block_bytes); result = 1; }
    printf("BT HOST %s: %u commands of the kernel answered, %llu objects made, at most %llu KiB at a time, %llu s of simulated time\n", result ? "FAILED" : "PASSED", host_cmd_count,
           (unsigned long long)blocks_ever, (unsigned long long)(block_peak >> 10), (unsigned long long)(now_ns / 1000000000));
    return result;
}
