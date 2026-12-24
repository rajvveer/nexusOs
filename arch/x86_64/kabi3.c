/* Linux ABI completeness, wave 3 (kabi3): rseq(2), openat2(2), splice(2) / tee(2) / vmsplice(2), statmount(2) /
 * listmount(2), and the io_uring / mqueue sysctls.
 *
 * rseq: one registration per thread (process.c struct task_rseq), inherited by fork, cleared by exec and for
 * CLONE_VM children (Linux rseq_fork). Every switch away from a thread (process.c task_yield: preemption, sleep,
 * migration) and every signal delivery marks it; before the thread next enters ring 3 (trap64's exit, task_start,
 * signal.c deliver) rseq_user_return / rseq_signal_deliver run Linux's rseq_ip_fixup - a thread interrupted inside a
 * registered critical section [start_ip, start_ip + post_commit_offset) resumes at abort_ip once the 32-bit
 * signature before abort_ip matches (else SIGSEGV), rseq_cs is cleared - and then write cpu_id_start, cpu_id,
 * node_id (0, one NUMA node) and mm_cid (= the CPU index: unique among the threads of a process running at once,
 * below the CPU count). AT_RSEQ_FEATURE_SIZE 28 / AT_RSEQ_ALIGN 32 are in the auxiliary vector, so glibc 2.41
 * registers its rseq area and sched_getcpu() reads cpu_id from it.
 *
 * openat2: Linux's open_how checks (E2BIG for unknown non-zero tails, strict flag/mode rules); RESOLVE_NO_SYMLINKS,
 * NO_MAGICLINKS, NO_XDEV, BENEATH and IN_ROOT walk the path component by component (lstat, readlink), RESOLVE_CACHED
 * with O_CREAT/O_TRUNC/O_TMPFILE is EAGAIN; the resolved path is then opened without following any link: one that was put
 * into the path after the walk (it may have waited for a FUSE daemon) is EAGAIN, as in Linux a rename during the walk.
 *
 * splice/tee/vmsplice: pipe-to-pipe and tee move bytes between the pipe rings (pipe.c pipe_splice); pipe-to-file/
 * socket peeks into a bounce buffer, writes, and consumes what was written; file-to-pipe reads at most the pipe's
 * free room. statmount/listmount read the caller's /proc/self/mountinfo (mount.c mount_proc_text): unique mount ids
 * are 0x80000000 + the mountinfo id (statx STATX_MNT_ID_UNIQUE agrees). */
#include "native.h"
#include "uaccess.h"
#include "nobkl.h"   /* lock3b */
#include "mount.h"
#include "blockdev.h"
#include "../../kernel/string.h"

static int64_t sys(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct registers r; memset(&r, 0, sizeof(r));
    r.rax = nr; r.rdi = a; r.rsi = b; r.rdx = c; r.r10 = d; r.r8 = e; r.r9 = f;
    r.cs = USER_CS; r.ss = USER_DS; r.flags = 0x202; r.vector = IOURING_SYSCALL_VECTOR;
    native_dispatch(&r); return (int64_t)r.rax;
}
struct registers* signal_fault(struct registers* r, unsigned number, int code, uint64_t address);

/* ---- rseq ---- */
struct rseq_cs { uint32_t version, flags; uint64_t start_ip, post_commit_offset, abort_ip; };
/* Linux rseq_ip_fixup: 0, or -errno (the thread gets SIGSEGV). */
static int rseq_fixup(struct task_rseq* t, struct registers* r) {
    uint64_t pointer; uint32_t flags;
    if (copy_from_user(&pointer, (const void*)(t->area + 8), 8)) return -14;
    if (!pointer) return 0;
    if (!user_range(pointer, 32)) return -22;
    struct rseq_cs cs; if (copy_from_user(&cs, (const void*)pointer, sizeof(cs))) return -14;
    if (cs.version || !user_range(cs.start_ip, 1) || !user_range(cs.abort_ip, 1) || cs.start_ip + cs.post_commit_offset < cs.start_ip ||
        !user_range(cs.start_ip + cs.post_commit_offset, 1) || cs.abort_ip - cs.start_ip < cs.post_commit_offset) return -22;
    uint32_t sig; if (copy_from_user(&sig, (const void*)(cs.abort_ip - 4), 4)) return -14;
    if (sig != t->sig) return -22;
    if (r->rip - cs.start_ip >= cs.post_commit_offset) return uput64(t->area + 8, 0);   /* outside: clear_rseq_cs */
    if (cs.flags) return -22;                                                           /* RSEQ_CS_FLAG_NO_RESTART_*: gone */
    if (copy_from_user(&flags, (const void*)(t->area + 16), 4)) return -14;
    if (flags) return -22;
    if (uput64(t->area + 8, 0)) return -14;
    r->rip = cs.abort_ip; return 0;
}
static int rseq_update(struct task_rseq* t, struct registers* r) {
    t->event = false;
    if (r->cs == USER_CS) { int e = rseq_fixup(t, r); if (e) return e; }
    uint32_t cpu = cpu_self()->index, ids[2] = {cpu, cpu}, tail[2] = {0, cpu};   /* cpu_id_start, cpu_id; node_id, mm_cid */
    if (copy_to_user((void*)t->area, ids, 8) || copy_to_user((void*)(t->area + 20), tail, 8)) return -14;
    return 0;
}
/* lock3b: the same update at trap64's return without the big lock (the area belongs to the running task; user copies fault
 * in like any BKL-free call's). False: run rseq_user_return under the lock (it raises the SIGSEGV); the update is idempotent. */
bool rseq_user_return_unlocked(struct registers* r) {
    struct task_rseq* t = task_rseq_state();
    if (!t || !t->area) { if (t) t->event = false; return true; }
    if (rseq_update(t, r)) { t->event = true; return false; }
    return true;
}
struct registers* rseq_user_return(struct registers* r) {
    struct task_rseq* t = task_rseq_state();
    if (!t || !t->area) { if (t) t->event = false; return r; }
    if (rseq_update(t, r)) { t->event = false; return signal_fault(r, 11, 128, 0); }   /* force_sigsegv: SI_KERNEL */
    return r;
}
void rseq_signal_deliver(struct registers* r) {
    struct task_rseq* t = task_rseq_state();
    if (!t || !t->area || !USER_MODE(r)) return;
    if (rseq_update(t, r)) signals_enqueue(signals_current(), 11, 128, 0, 0, 0, false);
}
static int64_t rseq_call(uint64_t area, uint32_t len, int32_t flags, uint32_t sig) {
    struct task_rseq* t = task_rseq_state(); if (!t) return -38;
    if (flags & 1) {   /* RSEQ_FLAG_UNREGISTER */
        if (flags & ~1) return -22;
        if (!t->area || area != t->area || len != t->len) return -22;
        if (sig != t->sig) return -1;
        uint32_t reset[2] = {0, 0xFFFFFFFFU}, tail[2] = {0, 0};   /* RSEQ_CPU_ID_UNINITIALIZED */
        if (copy_to_user((void*)area, reset, 8) || copy_to_user((void*)(area + 20), tail, 8)) return -14;
        *t = (struct task_rseq){0}; return 0;
    }
    if (flags) return -22;
    if (t->area) {
        if (area != t->area || len != t->len) return -22;
        return sig != t->sig ? -1 : -16;
    }
    if (len < 32 || (area & 31)) return -22;
    if (!user_range(area, len) || !accessible(area, len, true)) return -14;
    t->area = area; t->len = len; t->sig = sig; t->event = true;   /* cpu_id is written before ring 3 */
    return 0;
}

/* ---- openat2 ---- */
int kernel_path_at(uint64_t directory, char* path, bool follow, struct open_file** bound);
uint64_t task_yields(void);   /* process.c: changes when the task slept */
#define RESOLVE_NO_XDEV 1u
#define RESOLVE_NO_MAGICLINKS 2u
#define RESOLVE_NO_SYMLINKS 4u
#define RESOLVE_BENEATH 8u
#define RESOLVE_IN_ROOT 16u
#define RESOLVE_CACHED 32u
static bool magic_link(const char* path) {   /* /proc/<pid|self|thread-self>/.../<link>: fd/N, cwd, root, exe, ns/... */
    if (strncmp(path, "/proc/", 6)) return false;
    unsigned slashes = 0; for (const char* p = path + 6; *p; p++) if (*p == '/') slashes++;
    return slashes >= 1;
}
static void path_pop(char* path, unsigned floor) {
    unsigned n = strlen(path); while (n > floor && path[n - 1] != '/') n--;
    if (n > floor && n > 1) n--;
    if (n < floor) n = floor;
    path[n ? n : 1] = 0; if (!n) path[0] = '/';
}
static int path_join(char* path, const char* name, unsigned length) {
    unsigned n = strlen(path);
    if (n + 1 + length >= FAT32_PATH_MAX) return -36;
    if (n != 1 || path[0] != '/') path[n++] = '/';
    memcpy(path + n, name, length); path[n + length] = 0; return 0;
}
/* Walk `input` from `base` (absolute, canonical) under the RESOLVE_* rules into `out`. */
static int resolve_walk(const char* base, const char* input, uint32_t resolve, bool follow_last, char* out) {
    char* rest = kalloc(3 * FAT32_PATH_MAX); if (!rest) return -12;
    char *link = rest + FAT32_PATH_MAX, *root = rest + 2 * FAT32_PATH_MAX;   /* a copy: the walk sleeps, and a thread that shares it can change the root */
    strcpy(root, (resolve & (RESOLVE_BENEATH | RESOLVE_IN_ROOT)) ? base : filesystem_path(filesystem_current(), true));
    if (!root[0]) strcpy(root, "/");
    unsigned floor = strlen(root); if (floor > 1 && root[floor - 1] == '/') floor--;
    int error = 0, links = 0; struct linux_stat st; uint64_t start_dev = 0;
    if (strlen(input) >= FAT32_PATH_MAX) { kfree(rest, 3 * FAT32_PATH_MAX); return -36; }
    strcpy(rest, input);
    if (!native_path_stat(base, NULL, true, &st)) start_dev = st.dev;
    if (rest[0] == '/') { if (resolve & RESOLVE_BENEATH) { error = -18; goto done; } strcpy(out, root); }
    else strcpy(out, base);
    if ((resolve & RESOLVE_NO_XDEV) && !native_path_stat(out, NULL, true, &st) && st.dev != start_dev) { error = -18; goto done; }
    unsigned at = 0;
    while (rest[at]) {
        while (rest[at] == '/') at++;
        if (!rest[at]) break;
        unsigned end = at; while (rest[end] && rest[end] != '/') end++;
        bool last = true; for (unsigned k = end; rest[k]; k++) if (rest[k] != '/') { last = false; break; }
        unsigned length = end - at; const char* name = rest + at; at = end;
        if (length == 1 && name[0] == '.') continue;
        if (length == 2 && name[0] == '.' && name[1] == '.') {
            if (strlen(out) <= floor || !strcmp(out, root)) { if (resolve & RESOLVE_BENEATH) { error = -18; goto done; } continue; }
            path_pop(out, floor);
            if ((resolve & RESOLVE_NO_XDEV) && !native_path_stat(out, NULL, false, &st) && st.dev != start_dev) { error = -18; goto done; }
            continue;
        }
        unsigned parent = strlen(out);
        if ((error = path_join(out, name, length))) goto done;
        int missing = native_path_stat(out, NULL, false, &st);
        if (missing) { if (last) break; error = missing; goto done; }
        if ((st.mode & 0170000) == 0120000 && (!last || follow_last)) {
            bool magic = magic_link(out);
            if ((resolve & RESOLVE_NO_SYMLINKS) || (magic && (resolve & RESOLVE_NO_MAGICLINKS))) { error = -40; goto done; }
            if (magic && (resolve & (RESOLVE_BENEATH | RESOLVE_IN_ROOT))) { error = -18; goto done; }   /* nd_jump_link: scoped */
            if (++links > 40) { error = -40; goto done; }
            { bool mount_path_nosymfollow(const char* path); if (!magic && mount_path_nosymfollow(out)) { error = -40; goto done; } }   /* abi3b: MS_NOSYMFOLLOW */
            int n = kernel_readlink(out, link, FAT32_PATH_MAX); if (n < 0) { error = n; goto done; }
            if (magic && link[0] != '/') { error = -40; goto done; }   /* pipe:[..], socket:[..]: nothing to walk */
            if (last && (error = kernel_may_follow(out))) goto done;   /* fs.protected_symlinks */
            if (link[0] == '/') {
                if (resolve & RESOLVE_BENEATH) { error = -18; goto done; }
                strcpy(out, root);
                if ((resolve & RESOLVE_NO_XDEV) && !native_path_stat(out, NULL, true, &st) && st.dev != start_dev) { error = -18; goto done; }
            } else out[parent] = 0;
            unsigned tail = strlen(rest + at);
            if ((unsigned)n + 1 + tail >= FAT32_PATH_MAX) { error = -36; goto done; }
            char* rebuilt = kalloc(FAT32_PATH_MAX); if (!rebuilt) { error = -12; goto done; }
            memcpy(rebuilt, link, (unsigned)n); rebuilt[n] = '/'; strcpy(rebuilt + n + 1, rest + at);
            strcpy(rest, rebuilt); kfree(rebuilt, FAT32_PATH_MAX); at = 0;
            continue;
        }
        if ((resolve & RESOLVE_NO_XDEV) && st.dev != start_dev) { error = -18; goto done; }
    }
done:
    kfree(rest, 3 * FAT32_PATH_MAX);
    return error;
}
static int64_t openat2_call(int64_t directory, uint64_t address, uint64_t how_address, uint64_t size) {
    struct { uint64_t flags, mode, resolve; } how;
    if (size < 24) return -22;
    if (size > 4096) return -7;
    if (!accessible(how_address, size, false) || copy_from_user(&how, (const void*)how_address, 24)) return -14;
    for (uint64_t at = 24; at < size; at += 8) {   /* a newer struct: its extra fields must be zero (E2BIG) */
        uint64_t word = 0, part = size - at < 8 ? size - at : 8;
        if (copy_from_user(&word, (const void*)(how_address + at), part)) return -14;
        if (word) return -7;
    }
    uint64_t flags = how.flags;
    if (flags & ~0x7FFFC3ULL) return -22;
    bool create = (flags & 0x40) || (flags & 0x410000) == 0x410000;   /* O_CREAT, O_TMPFILE */
    if (create ? (how.mode & ~07777ULL) != 0 : how.mode != 0) return -22;
    if ((flags & 0x200000) && (flags & ~(0x200000ULL | 0x10000ULL | 0x20000ULL | 0x80000ULL))) return -22;   /* O_PATH */
    if ((flags & 0x400000) && ((flags & 0x410000) != 0x410000 || !(flags & 3))) return -22;                  /* O_TMPFILE */
    if ((flags & 0x40) && (flags & 0x10000)) return -22;                                                      /* O_CREAT | O_DIRECTORY */
    if (how.resolve & ~0x3FULL) return -22;
    if ((how.resolve & RESOLVE_BENEATH) && (how.resolve & RESOLVE_IN_ROOT)) return -22;
    if ((how.resolve & RESOLVE_CACHED) && (flags & (0x40 | 0x200 | 0x400000))) return -11;
    if (!(how.resolve & ~RESOLVE_CACHED)) return sys(257, (uint64_t)directory, address, flags, how.mode, 0, 0);
    char* paths = kalloc(3 * FAT32_PATH_MAX); if (!paths) return -12;
    char *input = paths, *base = paths + FAT32_PATH_MAX, *out = paths + 2 * FAT32_PATH_MAX;
    int64_t result = strncpy_from_user(input, address, FAT32_PATH_MAX);
    if (result >= FAT32_PATH_MAX) result = -36;
    else if (result == 0) result = -2;
    if (result > 0) {
        struct open_file* bound = NULL; strcpy(base, ".");
        result = directory == -100 ? 0 : fd_lookup((uint64_t)directory) ? 0 : -9;
        if (!result) result = kernel_path_at((uint64_t)directory, base, true, &bound);
        if (!result && bound) {   /* the directory descriptor itself: its path */
            struct linux_stat st; result = fd_description_stat(bound, &st);
            if (!result && (st.mode & 0170000) != 0040000) result = -20;
            if (!result) { const char* p = fd_internal_path(bound); if (strlen(p) >= FAT32_PATH_MAX) result = -36; else strcpy(base, p); }
        }
        for (unsigned attempt = 0; !result; attempt++) {   /* -EAGAIN: somebody changed the tree between the walk and the open */
            result = resolve_walk(base, input, (uint32_t)how.resolve, !(flags & 0x20000) && (flags & 0xC0) != 0xC0, out);
            if (!result) result = kernel_open_path(out, flags, how.mode);
            if (result != -11 || attempt == 2) break;
            result = 0;
        }
    }
    kfree(paths, 3 * FAT32_PATH_MAX); return result;
}

/* ---- splice / tee / vmsplice ---- */
static int pipe_wait_data(struct pipe_end* end, bool nonblock) {
    while (!pipe_available(end)) {
        if (!pipe_end_open(end, true)) return 1;   /* no writer: end of data */
        if (nonblock) return -11;
        int e = pipe_wait(end); if (e) return e;
    }
    return 0;
}
static int pipe_wait_room(struct pipe_end* end, bool nonblock) {
    while (!pipe_room(end)) {
        if (!pipe_end_open(end, false)) { signals_enqueue(signals_current(), 13, 0, task_visible_pid(task_pid()), task_kernel_uid(), 0, false); return -32; }
        if (nonblock) return -11;
        int e = pipe_wait(end); if (e) return e;
    }
    return 0;
}
/* At most 1 MiB at a time, in one read and one write: a message device hands over whole messages (libfuse's
 * SPLICE_READ loop reads /dev/fuse this way; Android's FuseDaemon does). */
static int64_t splice_copy(struct open_file* fi, int64_t off_in, struct open_file* fo, int64_t off_out, uint64_t length, bool nonblock) {
    struct pipe_end *pi = fd_pipe(fi), *po = fd_pipe(fo);
    int e = pi ? pipe_wait_data(pi, nonblock) : pipe_wait_room(po, nonblock); if (e) return e > 0 ? 0 : e;
    uint64_t n = pi ? pipe_available(pi) : pipe_room(po); if (n > length) n = length; if (n > (1u << 20)) n = 1u << 20;
    uint64_t size = (n + 4095) & ~4095ULL, buffer = native_scratch_map(size); if ((int64_t)buffer < 0) return (int64_t)buffer;
    int64_t result;
    if (pi) {   /* pipe -> file/socket: peek, write, consume what was written */
        result = pipe_peek_user(pi, buffer, n);
        if (result > 0) result = fd_transfer(fo, buffer, (uint64_t)result, off_out >= 0 ? (uint64_t)off_out : 0, off_out >= 0, true);
        if (result > 0) pipe_consume(pi, (uint64_t)result);
    } else {    /* file -> pipe: at most the free room */
        result = fd_transfer(fi, buffer, n, off_in >= 0 ? (uint64_t)off_in : 0, off_in >= 0, false);
        if (result > 0) result = fd_transfer(fo, buffer, (uint64_t)result, 0, false, true);
    }
    native_scratch_unmap(buffer, size); return result;
}
/* abi3b: Linux f_op->splice_read / splice_write - regular files, sockets, FIFOs and device nodes have them; anon-inode
 * files (epoll, eventfd, signalfd, timerfd, pidfd, inotify, io_uring, the mount API...) and directories do not: EINVAL
 * before any wait for pipe data or room (LTP splice07 hung on an empty pipe -> eventfd). */
static bool splice_capable(struct open_file* f) {
    struct linux_stat st; if (fd_description_stat(f, &st)) return false;
    unsigned type = st.mode & 0170000;
    return type == 0100000 || type == 0140000 || type == 0010000 || type == 0020000 || type == 0060000;
}
int64_t kabi3_splice(uint64_t in, int64_t off_in, uint64_t out, int64_t off_out, uint64_t length, uint32_t flags) {
    struct open_file *fi = fd_lookup(in), *fo = fd_lookup(out);
    if (!fi || !fo) return -9;
    uint64_t si = fd_status_flags(fi), so = fd_status_flags(fo);
    if ((si & 3) == 1 || (si & 0x200000) || !(so & 3) || (so & 0x200000)) return -9;
    struct pipe_end *pi = fd_pipe(fi), *po = fd_pipe(fo);
    if (!pi && !po) return -22;
    if ((pi && off_in != -1) || (po && off_out != -1)) return -29;
    if ((off_in != -1 && off_in < 0) || (off_out != -1 && off_out < 0)) return -22;
    if (!po && (so & 0x400)) return -22;   /* O_APPEND output file (Linux do_splice; kabi3 r2: was tested on the input side - LTP splice03) */
    if ((pi && !po && !splice_capable(fo)) || (po && !pi && !splice_capable(fi))) return -22;   /* abi3b */
    if (!length) return 0;
    fd_pin(fi); fd_pin(fo);   /* the waits sleep: another thread may close either descriptor meanwhile */
    int64_t result = pi && po ? pipe_splice(pi, po, length, (flags & 2) || ((si | so) & 0x800), false)
                              : splice_copy(fi, off_in, fo, off_out, length, (flags & 2) || ((pi ? si : so) & 0x800));
    fd_unpin(fo); fd_unpin(fi); return result;
}
int64_t kabi3_tee(uint64_t in, uint64_t out, uint64_t length, uint32_t flags) {
    struct open_file *fi = fd_lookup(in), *fo = fd_lookup(out);
    if (!fi || !fo) return -9;
    struct pipe_end *pi = fd_pipe(fi), *po = fd_pipe(fo);
    if (!pi || !po) return -22;
    if ((fd_status_flags(fi) & 3) == 1 || !(fd_status_flags(fo) & 3)) return -9;
    if (!length) return 0;
    fd_pin(fi); fd_pin(fo);
    int64_t result = pipe_splice(pi, po, length, (flags & 2) || ((fd_status_flags(fi) | fd_status_flags(fo)) & 0x800), true);
    fd_unpin(fo); fd_unpin(fi); return result;
}
static int64_t splice_call(struct registers* r) {
    uint64_t in = (uint32_t)r->rdi, out = (uint32_t)r->rdx; uint32_t flags = (uint32_t)r->r9;
    if (flags & ~0xFU) return -22;
    int64_t off_in = -1, off_out = -1;
    if (r->rsi) { if (!accessible(r->rsi, 8, true) || copy_from_user(&off_in, (const void*)r->rsi, 8)) return -14; if (off_in < 0) return -22; }
    if (r->r10) { if (!accessible(r->r10, 8, true) || copy_from_user(&off_out, (const void*)r->r10, 8)) return -14; if (off_out < 0) return -22; }
    struct open_file *fi = fd_lookup(in), *fo = fd_lookup(out);
    if (fi && fo && ((r->rsi && fd_pipe(fi)) || (r->r10 && fd_pipe(fo)))) return -29;
    int64_t result = kabi3_splice(in, off_in, out, off_out, r->r8, flags);
    if (result > 0 && r->rsi && accessible(r->rsi, 8, true)) uput64(r->rsi, (uint64_t)off_in + (uint64_t)result);
    if (result > 0 && r->r10 && accessible(r->r10, 8, true)) uput64(r->r10, (uint64_t)off_out + (uint64_t)result);
    return result;
}
/* A FUSE daemon: a /dev/fuse descriptor open in this process. libfuse edits the reply header after vmsplicing it,
 * which only Linux's page-referencing pipes see (these copy); it uses writev when vmsplice fails, so it does here. */
int kernel_file_device(struct open_file* f, struct input_reader** reader);   /* kernel.c: a device description's number, else -1 */
static bool fuse_daemon(void) {
    struct descriptor_table* table = fd_table_current();
    for (int fd = fd_next_number(table, 0); fd >= 0; fd = fd_next_number(table, (uint32_t)fd + 1)) {
        int device = kernel_file_device(fd_lookup_table(table, (uint64_t)fd), NULL);
        if (device >= (int)DEVICE_STORAGE && storage_pollable((unsigned)device)) return true;
    }
    return false;
}
static int64_t vmsplice_call(uint64_t fd, uint64_t vectors, uint64_t count, uint32_t flags) {
    if (flags & ~0xFU) return -22;
    struct open_file* f = fd_lookup(fd); if (!f) return -9;
    struct pipe_end* end = fd_pipe(f); if (!end) return -9;
    if (count > 1024) return -22;
    uint64_t status = fd_status_flags(f); bool writing = (status & 3) != 0;
    if (writing && fuse_daemon()) return -38;
    fd_pin(f);   /* the waits sleep: another thread may close the descriptor meanwhile */
    if (writing) {   /* abi3b: Linux vmsplice_to_pipe - wait for some room, fill what fits, return that (a 128 KiB vmsplice into a
                      * 64 KiB pipe returns 64 KiB; it blocked until a reader that only runs afterwards: LTP vmsplice01) */
        bool nonblock = (flags & 2) || (status & 0x800);
        int64_t result = pipe_wait_room(end, nonblock);
        if (!result && fd_peek(fd) != f) result = -9;   /* closed while it waited: the number may be another file's by now */
        if (!result) {
            uint64_t saved = fd_flags_exchange(f, fd_status_flags(f) | 0x800);
            result = sys(20, fd, vectors, count, 0, 0, 0);
            fd_flags_exchange(f, (fd_status_flags(f) & ~0x800ULL) | (saved & 0x800));
            if (result == -11 && !nonblock && fd_peek(fd) == f) result = sys(20, fd, vectors, count, 0, 0, 0);   /* an atomic (<= PIPE_BUF) write the room cannot take yet */
        }
        fd_unpin(f); return result;
    }
    uint64_t saved = (flags & 2) ? fd_flags_exchange(f, status | 0x800) : 0;
    int64_t result = sys(19, fd, vectors, count, 0, 0, 0);
    if (flags & 2) fd_flags_exchange(f, (fd_status_flags(f) & ~0x800ULL) | (saved & 0x800));
    fd_unpin(f); return result;
}

/* ---- statmount / listmount ---- */
struct mnt_line { uint32_t id, parent, major, minor; char *root, *point, *options, *optional, *type, *source, *super; int up; bool below; };   /* up, below: listmount */
static char* field(char** cursor) {   /* next space-separated field (NUL-terminated in place) */
    char* p = *cursor; while (*p == ' ') p++;
    char* start = p; while (*p && *p != ' ' && *p != '\n') p++;
    if (*p == ' ') *p++ = 0; else if (*p) *p = 0;
    *cursor = p; return start;
}
static uint32_t number(const char* text) { uint32_t v = 0; while (*text >= '0' && *text <= '9') v = v * 10 + (uint32_t)(*text++ - '0'); return v; }
static void unescape(char* s) {   /* mountinfo's octal escapes back to bytes */
    char* o = s;
    for (char* p = s; *p; p++) {
        if (p[0] == '\\' && p[1] >= '0' && p[1] <= '3' && p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
            *o++ = (char)((p[1] - '0') * 64 + (p[2] - '0') * 8 + (p[3] - '0')); p += 3;
        } else *o++ = *p;
    }
    *o = 0;
}
#define MOUNT_TEXT 65536
/* The caller's mountinfo split into lines; returns the count (<= capacity), -errno. */
static int mount_table(char* text, struct mnt_line* lines, unsigned capacity) {
    unsigned used = mount_proc_text(text, MOUNT_TEXT - 1, true); text[used] = 0;
    int count = 0;
    for (char* line = text; *line && count < (int)capacity;) {
        char* end = line; while (*end && *end != '\n') end++;
        char* next = *end ? end + 1 : end; *end = 0;
        struct mnt_line* m = &lines[count]; char* cursor = line;
        m->id = number(field(&cursor)); m->parent = number(field(&cursor));
        char* dev = field(&cursor); m->major = number(dev); while (*dev && *dev != ':') dev++; m->minor = *dev ? number(dev + 1) : 0;
        m->root = field(&cursor); m->point = field(&cursor); m->options = field(&cursor);
        static char none[1];
        while (*cursor == ' ') cursor++;
        char* dash;   /* optional fields, then " - " */
        if (cursor[0] == '-' && (cursor[1] == ' ' || !cursor[1])) { m->optional = none; dash = cursor; }
        else { dash = strstr(cursor, " - "); if (!dash) { line = next; continue; } *dash++ = 0; m->optional = cursor; }
        cursor = dash + 1;
        m->type = field(&cursor); m->source = field(&cursor); m->super = field(&cursor);
        unescape(m->root); unescape(m->point); unescape(m->source);
        if (m->id) count++;
        line = next;
    }
    return count;
}
static bool option_has(const char* list, const char* name) {
    unsigned n = strlen(name);
    for (const char* p = list; *p;) {
        const char* e = p; while (*e && *e != ',') e++;
        if ((unsigned)(e - p) == n && !strncmp(p, name, n)) return true;
        p = *e ? e + 1 : e;
    }
    return false;
}
static uint64_t optional_value(const char* list, const char* key) {   /* "shared:3 master:1" */
    unsigned n = strlen(key);
    for (const char* p = list; *p;) {
        while (*p == ' ') p++;
        if (!strncmp(p, key, n)) return number(p + n);
        while (*p && *p != ' ') p++;
    }
    return 0;
}
static uint64_t fs_magic(const char* type) {
    static const struct { const char* name; uint64_t magic; } table[] = {
        {"ext4", 0xEF53}, {"ext3", 0xEF53}, {"ext2", 0xEF53}, {"vfat", 0x4D44}, {"msdos", 0x4D44}, {"exfat", 0x2011BAB0},
        {"proc", 0x9FA0}, {"sysfs", 0x62656572}, {"tmpfs", 0x01021994}, {"devtmpfs", 0x01021994}, {"devpts", 0x1CD1},
        {"cgroup2", 0x63677270}, {"mqueue", 0x19800202}, {"iso9660", 0x9660}, {"fuse", 0x65735546}, {"fuseblk", 0x65735546},
        {"overlay", 0x794C7630}, {"securityfs", 0x73636673}, {"debugfs", 0x64626720}, {"bpf", 0xCAFE4A11}, {"tracefs", 0x74726163}};
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) if (!strcmp(type, table[i].name)) return table[i].magic;
    return 0;
}
static uint64_t mount_namespace_id(void) {
    struct linux_stat st; return native_path_stat("/proc/self/ns/mnt", NULL, true, &st) ? 0 : st.ino;
}
#define UNIQUE 0x80000000ULL
static int read_request(uint64_t address, uint64_t* id, uint64_t* param) {
    uint32_t head[2]; uint64_t rest[3] = {0, 0, 0};
    if (!accessible(address, 8, false) || copy_from_user(head, (const void*)address, 8)) return -14;
    if (head[0] < 24) return -22;
    if (head[0] > 4096) return -7;
    if (head[1]) return -22;
    if (!accessible(address, head[0], false) || copy_from_user(rest, (const void*)(address + 8), head[0] >= 32 ? 24 : 16)) return -14;
    for (uint64_t at = 32; at < head[0]; at += 8) {
        uint64_t word = 0, part = head[0] - at < 8 ? head[0] - at : 8;
        if (copy_from_user(&word, (const void*)(address + at), part)) return -14;
        if (word) return -7;
    }
    if (head[0] >= 32 && rest[2] && rest[2] != mount_namespace_id()) return -2;   /* mnt_ns_id of another namespace */
    *id = rest[0]; *param = rest[1]; return 0;
}
struct sm_buffer { uint8_t* data; uint64_t capacity, used; bool overflow; };
static uint32_t sm_string(struct sm_buffer* b, const char* s) {
    uint64_t n = strlen(s) + 1, offset = b->used - 512;
    if (b->used + n > b->capacity) { b->overflow = true; return 0; }
    memcpy(b->data + b->used, s, n); b->used += n; return (uint32_t)offset;
}
static int64_t statmount_call(uint64_t request, uint64_t buffer, uint64_t size, uint64_t flags) {
    if (flags) return -22;
    uint64_t id, mask; int e = read_request(request, &id, &mask); if (e) return e;
    if (id <= UNIQUE) return -22;
    if (id - UNIQUE > 0xFFFFFFFFULL) return -2;   /* a unique id no mount has: ENOENT */
    if (!accessible(buffer, size, true)) return -14;
    char* text = kalloc(MOUNT_TEXT); struct mnt_line* lines = kalloc(512 * sizeof(struct mnt_line));
    uint64_t capacity = size < MOUNT_TEXT ? (size < 512 ? 512 : size) : MOUNT_TEXT;
    uint8_t* out = kalloc(capacity);
    int64_t result = 0;
    if (!text || !lines || !out) { result = -12; goto done; }
    int count = mount_table(text, lines, 512);
    struct mnt_line* m = NULL;
    for (int i = 0; i < count; i++) if (lines[i].id == id - UNIQUE) m = &lines[i];
    if (!m) {   /* abi3b: a mount of the namespace outside the caller's root: EPERM without CAP_SYS_ADMIN (Linux) */
        bool mount_id_in_namespace(uint32_t id);
        result = mount_id_in_namespace((uint32_t)(id - UNIQUE)) && !credentials_capable(credentials_current(), NULL, 21) ? -1 : -2; goto done;
    }
    struct sm_buffer b = {out, size < capacity ? size : capacity, 512, false};
    uint32_t* w32 = (uint32_t*)out; uint64_t* w64 = (uint64_t*)out;   /* struct statmount, 512 bytes */
    uint64_t done_mask = 0;
    if (mask & 1) {   /* STATMOUNT_SB_BASIC */
        w32[4] = m->major; w32[5] = m->minor; w64[3] = fs_magic(m->type);
        w32[8] = (option_has(m->super, "ro") ? 1u : 0) | (option_has(m->super, "sync") ? 16u : 0) | (option_has(m->super, "dirsync") ? 128u : 0) | (option_has(m->super, "lazytime") ? 1u << 25 : 0);
        done_mask |= 1;
    }
    if (mask & 2) {   /* STATMOUNT_MNT_BASIC */
        bool root = m->parent == m->id || !m->parent; bool parent_known = false;
        for (int i = 0; i < count; i++) if (lines[i].id == m->parent) parent_known = true;
        w64[5] = UNIQUE + m->id; w64[6] = UNIQUE + (root || !parent_known ? m->id : m->parent);
        w32[14] = m->id; w32[15] = parent_known ? m->parent : m->id;
        w64[8] = (option_has(m->options, "ro") ? 1u : 0) | (option_has(m->options, "nosuid") ? 2u : 0) | (option_has(m->options, "nodev") ? 4u : 0) |
                 (option_has(m->options, "noexec") ? 8u : 0) | (option_has(m->options, "noatime") ? 0x10u : option_has(m->options, "strictatime") ? 0x20u : 0) |
                 (option_has(m->options, "nodiratime") ? 0x80u : 0) | (option_has(m->options, "nosymfollow") ? 0x200000u : 0);
        uint64_t shared = optional_value(m->optional, "shared:"), master = optional_value(m->optional, "master:");
        w64[9] = (shared ? 1ULL << 20 : 0) | (master ? 1ULL << 19 : 0) | (strstr(m->optional, "unbindable") ? 1ULL << 17 : 0);
        if (!shared && !master && !strstr(m->optional, "unbindable")) w64[9] = 1ULL << 18;   /* MS_PRIVATE */
        w64[10] = shared; w64[11] = master;
        done_mask |= 2;
    }
    if (mask & 4) {   /* abi3b: a slave's dominating peer group - mountinfo omits propagate_from when it is the master (LTP statmount04) */
        uint64_t from = optional_value(m->optional, "propagate_from:");
        w64[12] = from ? from : optional_value(m->optional, "master:"); done_mask |= 4;
    }
    if (mask & 8) { w32[26] = sm_string(&b, m->root); done_mask |= 8; }
    if (mask & 0x10) { w32[27] = sm_string(&b, m->point); done_mask |= 0x10; }
    char type[64]; strncpy(type, m->type, 63); type[63] = 0; char* dot = type; while (*dot && *dot != '.') dot++;
    bool sub = *dot != 0; if (sub) *dot = 0;
    if (mask & 0x20) { w32[9] = sm_string(&b, type); done_mask |= 0x20; }
    if (mask & 0x40) { w64[14] = mount_namespace_id(); done_mask |= 0x40; }
    if (mask & 0x80) {   /* STATMOUNT_MNT_OPTS: the filesystem's options without ro/rw */
        char opts[512]; unsigned n = 0; opts[0] = 0;
        for (const char* p = m->super; *p;) {
            const char* e = p; while (*e && *e != ',') e++;
            unsigned len = (unsigned)(e - p);
            if (!((len == 2 && (!strncmp(p, "ro", 2) || !strncmp(p, "rw", 2)))) && n + len + 2 < sizeof(opts)) { if (n) opts[n++] = ','; memcpy(opts + n, p, len); n += len; opts[n] = 0; }
            p = *e ? e + 1 : e;
        }
        w32[1] = sm_string(&b, opts); done_mask |= 0x80;
    }
    if ((mask & 0x100) && sub) { w32[30] = sm_string(&b, dot + 1); done_mask |= 0x100; }
    if (mask & 0x200) { w32[31] = sm_string(&b, m->source); done_mask |= 0x200; }
    if (b.overflow) { result = -75; goto done; }
    w32[0] = (uint32_t)b.used; w64[1] = done_mask;
    result = copy_to_user((void*)buffer, out, b.used < size ? b.used : size) ? -14 : 0;
done:
    if (text) kfree(text, MOUNT_TEXT);
    if (lines) kfree(lines, 512 * sizeof(struct mnt_line));
    if (out) kfree(out, capacity);
    return result;
}
static int64_t listmount_call(uint64_t request, uint64_t ids, uint64_t count, uint64_t flags) {
    if (flags & ~1ULL) return -22;   /* LISTMOUNT_REVERSE */
    uint64_t id, last; int e = read_request(request, &id, &last); if (e) return e;
    if (id != ~0ULL && id <= UNIQUE) return -22;
    if (id != ~0ULL && id - UNIQUE > 0xFFFFFFFFULL) return -2;   /* LTP listmount04: ENOENT */
    if (last && (last <= UNIQUE || last - UNIQUE > 0xFFFFFFFFULL)) return -22;
    if (count > 1000000) count = 1000000;
    if (count && !accessible(ids, count * 8, true)) return -14;
    char* text = kalloc(MOUNT_TEXT); struct mnt_line* lines = kalloc(512 * sizeof(struct mnt_line));
    int64_t result = 0;
    if (!text || !lines) { result = -12; goto done; }
    int n = mount_table(text, lines, 512);
    uint32_t top = 0;
    if (id == ~0ULL) { for (int i = 0; i < n; i++) { bool has_parent = false; for (int k = 0; k < n; k++) if (k != i && lines[k].id == lines[i].parent) has_parent = true; if (!has_parent) { top = lines[i].id; break; } } }
    else {
        top = (uint32_t)(id - UNIQUE); bool found = false; for (int i = 0; i < n; i++) if (lines[i].id == top) found = true;
        bool mount_id_in_namespace(uint32_t id);   /* abi3b: outside the caller's root: EPERM without CAP_SYS_ADMIN */
        if (!found) { result = mount_id_in_namespace(top) && !credentials_capable(credentials_current(), NULL, 21) ? -1 : -2; goto done; }
    }
    /* The subtree of `top`, itself included. Each parent is looked up once: with the big lock held 512 mounts must be done quickly. */
    for (int i = 0; i < n; i++) { lines[i].up = -1; for (int k = 0; k < n; k++) if (k != i && lines[k].id == lines[i].parent) lines[i].up = k; }
    for (int i = 0; i < n; i++) {
        int at = i, steps = 0; while (at >= 0 && lines[at].id != top && ++steps <= n) at = lines[at].up;
        lines[i].below = at >= 0 && lines[at].id == top;
    }
    bool reverse = flags & 1; uint64_t written = 0, cursor = last ? last - UNIQUE : (reverse ? 0x100000000ULL : 0);
    while (written < count) {
        int best = -1;
        for (int i = 0; i < n; i++) {
            uint32_t v = lines[i].id;
            if (!lines[i].below || (reverse ? v >= cursor : v <= cursor)) continue;
            if (best < 0 || (reverse ? v > lines[best].id : v < lines[best].id)) best = i;
        }
        if (best < 0) break;
        cursor = lines[best].id;
        if (uput64(ids + written * 8, UNIQUE + lines[best].id)) { result = -14; goto done; }
        written++;
    }
    result = (int64_t)written;
done:
    if (text) kfree(text, MOUNT_TEXT);
    if (lines) kfree(lines, 512 * sizeof(struct mnt_line));
    return result;
}

/* ---- sysctls: kernel.io_uring_disabled, kernel.io_uring_group (iouring.c), kernel.tainted ---- */
extern volatile uint32_t kernel_taint;   /* crashlog.c: an oops, a warning, a soft lockup */
/* kabi3 round 2: integer sysctls LTP and programs read or set (Linux defaults and proc_dointvec_minmax ranges). */
static struct { const char* name; int64_t value, min, max; } knobs[] = {
    {"sys/fs/pipe-max-size", 1048576, 4096, 1048576}, {"sys/fs/pipe-user-pages-soft", 16384, 0, 0x7FFFFFFF},
    {"sys/fs/pipe-user-pages-hard", 0, 0, 0x7FFFFFFF}, {"sys/fs/lease-break-time", 45, 0, 0x7FFFFFFF}, {"sys/fs/leases-enable", 1, 0, 1},
    {"sys/kernel/core_uses_pid", 0, 0, 1}, {"sys/kernel/keys/root_maxkeys", 1000000, 1, 0x7FFFFFFF},
    {"sys/kernel/keys/root_maxbytes", 25000000, 1, 0x7FFFFFFF}, {"sys/kernel/keys/maxkeys", 200, 1, 0x7FFFFFFF},
    {"sys/kernel/keys/maxbytes", 20000, 1, 0x7FFFFFFF}, {"sys/kernel/keys/gc_delay", 300, 0, 0x7FFFFFFF},
    {"sys/kernel/pid_max", 4194304, 301, 4194304}, {"sys/fs/inotify/max_user_instances", 128, 0, 0x7FFFFFFF},
    {"sys/fs/inotify/max_user_watches", 65536, 0, 0x7FFFFFFF}, {"sys/fs/inotify/max_queued_events", 16384, 0, 0x7FFFFFFF},
    {"sys/fs/protected_hardlinks", 1, 0, 1}, {"sys/fs/protected_symlinks", 1, 0, 1},   /* vfs.c disk_may_link, kernel.c may_follow_link */
    {"sys/kernel/unprivileged_bpf_disabled", 2, 1, 2},   /* abi3b: bpf(2) needs CAP_BPF/CAP_SYS_ADMIN (0 is not offered: no unprivileged eBPF) */
};
static char core_pattern[128] = "core"; static int32_t printk_levels[4] = {4, 4, 1, 7};
int64_t kabi3_knob(const char* name) {   /* the current value (pipe.c, inotify.c): -1 if unknown */
    for (unsigned i = 0; i < sizeof(knobs) / sizeof(knobs[0]); i++) if (!strcmp(knobs[i].name, name)) return knobs[i].value;
    return -1;
}
uint32_t kabi3_proc_mode(const char* name) {
    if (!strcmp(name, "sys/kernel/io_uring_disabled") || !strcmp(name, "sys/kernel/io_uring_group") || !strcmp(name, "sys/kernel/tainted")) return 0100644;
    if (!strncmp(name, "sys/fs/protected_", 17)) return 0100600;
    if (kabi3_knob(name) >= 0 || !strcmp(name, "sys/kernel/printk") || !strcmp(name, "sys/kernel/core_pattern")) return 0100644;
    if (!strcmp(name, "sys/kernel/version")) return 0100444;
    return mqueue_proc_mode(name);
}
int kabi3_proc_text(const char* name, char* out, unsigned capacity) {
    char number[24];
    if (!strcmp(name, "sys/kernel/io_uring_disabled")) { number64((uint64_t)iouring_disabled, number); }
    else if (!strcmp(name, "sys/kernel/io_uring_group")) { if (iouring_group < 0) strcpy(number, "-1"); else number64((uint64_t)iouring_group, number); }
    else if (!strcmp(name, "sys/kernel/tainted")) number64(kernel_taint, number);
    else if (kabi3_knob(name) >= 0) number64((uint64_t)kabi3_knob(name), number);
    else if (!strcmp(name, "sys/kernel/printk") || !strcmp(name, "sys/kernel/core_pattern") || !strcmp(name, "sys/kernel/version")) {
        char line[160]; line[0] = 0;
        if (name[11] == 'p') { char v[16]; for (unsigned i = 0; i < 4; i++) { number64((uint64_t)printk_levels[i], v); strcat(line, v); strcat(line, i < 3 ? "\t" : ""); } }
        else if (name[11] == 'c') strcpy(line, core_pattern);
        else strcpy(line, "#1 SMP PREEMPT_DYNAMIC NexusOS");
        unsigned n = strlen(line); if (n + 2 > capacity) return -22;
        memcpy(out, line, n); out[n] = '\n'; out[n + 1] = 0; return (int)n + 1;
    }
    else return mqueue_proc_text(name, out, capacity);
    unsigned n = strlen(number); if (n + 2 > capacity) return -22;
    memcpy(out, number, n); out[n] = '\n'; out[n + 1] = 0; return (int)n + 1;
}
static int parse_int(const char* text, int64_t* value) {
    bool negative = *text == '-'; if (negative) text++;
    if (*text < '0' || *text > '9') return -22;
    int64_t v = 0; while (*text >= '0' && *text <= '9') { v = v * 10 + (*text++ - '0'); if (v > 0xFFFFFFFFLL) return -22; }
    while (*text == ' ' || *text == '\n' || *text == '\t') text++;
    if (*text) return -22;
    *value = negative ? -v : v; return 0;
}
int64_t kabi3_sysctl_write(const char* name, const char* text) {
    if (mqueue_proc_mode(name)) return mqueue_sysctl_write(name, text);
    if (!credentials_capable(credentials_current(), NULL, 21)) return -1;   /* CAP_SYS_ADMIN (proc_dointvec_minmax on a 0644 root file) */
    if (!strcmp(name, "sys/kernel/core_pattern")) {   /* a string: kept (no core dumps are written) */
        unsigned n = strlen(text); while (n && (text[n - 1] == '\n' || text[n - 1] == ' ')) n--;
        if (n >= sizeof(core_pattern)) return -22;
        memcpy(core_pattern, text, n); core_pattern[n] = 0; return 0;
    }
    if (!strcmp(name, "sys/kernel/printk")) {
        int64_t v[4] = {printk_levels[0], printk_levels[1], printk_levels[2], printk_levels[3]}; const char* t = text;
        for (unsigned i = 0; i < 4; i++) {
            while (*t == ' ' || *t == '\t') t++;
            if (*t < '0' || *t > '9') { if (!i) return -22; break; }
            int64_t x = 0; while (*t >= '0' && *t <= '9') x = x * 10 + (*t++ - '0'); v[i] = x;
        }
        for (unsigned i = 0; i < 4; i++) printk_levels[i] = (int32_t)v[i];
        return 0;
    }
    int64_t v; int e = parse_int(text, &v); if (e) return e;
    if (!strcmp(name, "sys/kernel/io_uring_disabled")) { if (v < 0 || v > 2) return -22; iouring_disabled = (int)v; return 0; }
    if (!strcmp(name, "sys/kernel/io_uring_group")) { if (v < -1 || v > 0x7FFFFFFF) return -22; iouring_group = v; return 0; }
    if (!strcmp(name, "sys/kernel/tainted")) { if (v < 0) return -22; __atomic_fetch_or(&kernel_taint, (uint32_t)v, __ATOMIC_RELAXED); return 0; }   /* bits only add (Linux) */
    for (unsigned i = 0; i < sizeof(knobs) / sizeof(knobs[0]); i++)
        if (!strcmp(knobs[i].name, name)) { if (v < knobs[i].min || v > knobs[i].max) return -22; knobs[i].value = v; return 0; }
    return -2;
}

int64_t kabi3_call(struct registers* r) {
    switch (r->rax) {
    case 334: return rseq_call(r->rdi, (uint32_t)r->rsi, (int32_t)r->rdx, (uint32_t)r->r10);
    case 437: return openat2_call((int64_t)(int32_t)r->rdi, r->rsi, r->rdx, r->r10);
    case 275: return splice_call(r);
    case 276: return (r->r10 & ~0xFULL) ? -22 : kabi3_tee((uint32_t)r->rdi, (uint32_t)r->rsi, r->rdx, (uint32_t)r->r10);
    case 278: return vmsplice_call((uint32_t)r->rdi, r->rsi, r->rdx, (uint32_t)r->r10);
    case 457: return statmount_call(r->rdi, r->rsi, r->rdx, r->r10);
    case 458: return listmount_call(r->rdi, r->rsi, r->rdx, r->r10);
    }
    return -38;
}
