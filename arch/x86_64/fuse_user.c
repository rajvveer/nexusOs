/* Files served by a FUSE daemon: the daemon and its users in one program (/nexus/test-fuse, tests/test_x64_fuse.py; as root).
 * The kernel waits for a process here, which may be slow, wrong, dead or silent, and nothing else may stand still or break by
 * that. Every case runs in a process of its own with a time limit: "[64] FUSE RUN: case", then "[64] FUSE PASS: case", or
 * lines with "[64] FUSE FAIL" (a case that hangs is named, with the system calls its threads are in). The daemon keeps its
 * files in shared memory, so the test looks at them directly. Its knobs (hang, delay, error: by opcode) are for files whose
 * name begins with "slow", or for all of them (everything). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char* testing = "main";
static int failures;
static void fail(int line, const char* what) { int e = errno; dprintf(1, "[64] FUSE FAIL %s:%d: %s (errno %d)\n", testing, line, what, e); failures++; errno = e; }
#define CHECK(x) do { if (!(x)) fail(__LINE__, #x); } while (0)
#define NEED(x) do { if (!(x)) { fail(__LINE__, #x); _exit(1); } } while (0)   /* nothing that follows would make sense */
static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }
static void pause_ms(int ms) { struct timespec t = {ms / 1000, ms % 1000 * 1000000L}; while (nanosleep(&t, &t) && errno == EINTR) ; }
#define WAIT(condition, ms) ({ int64_t end_ = now() + (ms); bool ok_; while (!(ok_ = (condition)) && now() < end_) pause_ms(5); ok_; })

/* ---------------- the daemon ---------------- */
#define NODES 800
#define HANDLES 8192
#define KEPT 64
#define DAEMONS 3
#define ROOM (64u << 10)      /* of a file that a user creates */
#define POOL (48u << 20)
#define REQUEST (128u * 1024 + 4096)
struct node { uint64_t parent, size, room, data, mtime; int64_t known; uint32_t mode, uid, links; unsigned seed; bool slow; char name[256]; };   /* parent 0: has no name any more */
struct fs {
    int dev; uint32_t uid; char point[80]; bool apart, pause_after_unlink; pthread_mutex_t lock; pthread_t threads[DAEMONS];
    volatile int hang[64], delay[64], error[64], count[64], everything;
    volatile int held, opens, closes, wrong, ready, command;
    volatile uint32_t opener;                         /* who asked for the last OPEN */
    volatile unsigned valid;                          /* seconds that names and attributes are good for */
    volatile uint64_t number;                         /* the inode number of every file (0: their own) */
    char watch[16]; volatile int watched, vanish;     /* that LOOKUP of the name `watch` finds it gone */
    unsigned nodes, handles; uint64_t used, handle[HANDLES], kept[KEPT];
    struct node node[NODES]; uint8_t pool[];
};
static uint8_t pattern(unsigned seed, uint64_t i) { return (uint8_t)(i * 31 + (i >> 8) * 7 + seed * 13 + 1); }
static bool patterned(const uint8_t* p, unsigned seed, uint64_t from, uint64_t to) { for (uint64_t i = from; i < to; i++) if (p[i] != pattern(seed, i)) return false; return true; }
static uint64_t id(struct fs* f, const struct node* n) { return (uint64_t)(n - f->node) + 1; }
static struct node* get(struct fs* f, uint64_t number) { return number && number <= f->nodes ? &f->node[number - 1] : NULL; }
static struct node* child(struct fs* f, uint64_t parent, const char* name) {
    for (unsigned i = 1; i < f->nodes; i++) if (f->node[i].parent == parent && !strcmp(f->node[i].name, name)) return &f->node[i];
    return NULL;
}
static struct node* add(struct fs* f, uint64_t parent, const char* name, uint32_t mode, uint64_t size, uint64_t room, unsigned seed) {
    if (f->nodes == NODES || f->used + room + 4096 > POOL) return NULL;
    struct node* n = &f->node[f->nodes]; memset(n, 0, sizeof(*n));
    n->mode = mode; n->size = size; n->room = room; n->data = f->used; n->seed = seed; n->uid = f->uid; n->links = S_ISDIR(mode) ? 2 : 1; n->mtime = 1700000000;
    n->slow = !strncmp(name, "slow", 4); strcpy(n->name, name); f->used += (room + 4095) & ~4095ULL;
    for (uint64_t i = 0; i < size; i++) f->pool[n->data + i] = pattern(seed, i);
    n->parent = parent; f->nodes++; return n;
}
static uint8_t* bytes(struct fs* f, const struct node* n) { return f->pool + n->data; }
static struct node* put(struct fs* f, uint64_t parent, const char* name, uint32_t mode, uint64_t size, unsigned seed) {   /* a file the kernel does not know yet */
    pthread_mutex_lock(&f->lock); struct node* n = add(f, parent, name, mode, size, size * 2 + 4096, seed); pthread_mutex_unlock(&f->lock); NEED(n); return n;
}
static void attributes(struct fs* f, struct node* n, struct fuse_attr* a) {
    memset(a, 0, sizeof(*a)); a->ino = f->number ? f->number : id(f, n); a->size = S_ISDIR(n->mode) ? 0 : n->size; a->blocks = (a->size + 511) / 512;
    a->atime = a->mtime = a->ctime = n->mtime; a->mode = n->mode; a->nlink = n->links; a->uid = a->gid = n->uid; a->blksize = 4096;
}
static void enter(struct fs* f, struct node* n, struct fuse_entry_out* o) {
    memset(o, 0, sizeof(*o)); o->nodeid = id(f, n); o->entry_valid = o->attr_valid = f->valid; attributes(f, n, &o->attr); n->known++;
}
static uint64_t handle_new(struct fs* f, struct node* n) { f->opens++; uint64_t h = ++f->handles % HANDLES; f->handle[h] = id(f, n); return h; }
static void reply(struct fs* f, const struct fuse_in_header* h, int error, const void* data, size_t size) {
    if (error) size = 0;
    struct fuse_out_header o = {(uint32_t)(sizeof(o) + size), -error, h->unique}; struct iovec v[2] = {{&o, sizeof(o)}, {(void*)data, size}};
    if (writev(f->dev, v, size ? 2 : 1) < 0 && errno != ENOENT && errno != ENODEV) f->wrong++;
}
static int resize(struct fs* f, struct node* n, uint64_t size) {
    if (size > n->room) return ENOSPC;
    if (size > n->size) memset(bytes(f, n) + n->size, 0, size - n->size);
    n->size = size; return 0;
}
static void answer(struct fs* f, const uint8_t* request) {
    const struct fuse_in_header* h = (const void*)request; const void* in = h + 1; const char* name = in; int e = 0;
    struct { struct fuse_entry_out entry; struct fuse_open_out open; } made; memset(&made, 0, sizeof(made));
    pthread_mutex_lock(&f->lock);
    struct node *n = get(f, h->nodeid), *m = NULL; if (h->opcode < 64) f->count[h->opcode]++;
    if (!n && h->opcode != FUSE_INIT && h->opcode != FUSE_INTERRUPT && h->opcode != FUSE_BATCH_FORGET) { f->wrong++; if (h->opcode != FUSE_FORGET) reply(f, h, ENOENT, NULL, 0); pthread_mutex_unlock(&f->lock); return; }
    switch (h->opcode) {
    case FUSE_INIT: {
        struct fuse_init_out o = {.major = 7, .minor = 31, .max_readahead = 131072, .flags = FUSE_BIG_WRITES | FUSE_ASYNC_READ, .max_background = 12, .congestion_threshold = 9, .max_write = 131072, .time_gran = 1};
        reply(f, h, 0, &o, sizeof(o)); break;
    }
    case FUSE_LOOKUP:
        m = child(f, h->nodeid, name);
        if (m && !strcmp(name, f->watch) && ++f->watched == f->vanish) { m->parent = 0; m = NULL; }
        if (m) enter(f, m, &made.entry);
        reply(f, h, m ? 0 : ENOENT, &made.entry, sizeof(made.entry)); break;
    case FUSE_FORGET: n->known -= (int64_t)((const struct fuse_forget_in*)in)->nlookup; if (n->known < 0) f->wrong++; break;
    case FUSE_BATCH_FORGET: case FUSE_INTERRUPT: break;
    case FUSE_SETATTR: {
        const struct fuse_setattr_in* s = in;
        if (s->valid & FATTR_SIZE) e = resize(f, n, s->size);
        if (s->valid & FATTR_MODE) n->mode = (n->mode & S_IFMT) | (s->mode & 07777);
        if (s->valid & FATTR_UID) n->uid = s->uid;
        if (s->valid & FATTR_MTIME) n->mtime = s->mtime;
    }   /* fall through */
    case FUSE_GETATTR: { struct fuse_attr_out o = {.attr_valid = f->valid}; attributes(f, n, &o.attr); reply(f, h, e, &o, sizeof(o)); break; }
    case FUSE_OPEN: case FUSE_OPENDIR:   /* (like most daemons, not without a name) */
        f->opener = h->uid; if (!n->links) e = ENOENT; else made.open.fh = handle_new(f, n);
        reply(f, h, e, &made.open, sizeof(made.open)); break;
    case FUSE_CREATE: {
        const struct fuse_create_in* c = in; name = (const char*)(c + 1);
        if (!(m = child(f, h->nodeid, name))) m = add(f, h->nodeid, name, S_IFREG | (c->mode & ~c->umask & 07777), 0, ROOM, 0);
        if (m) { enter(f, m, &made.entry); made.open.fh = handle_new(f, m); }
        reply(f, h, m ? 0 : ENOSPC, &made, sizeof(made)); break;
    }
    case FUSE_MKDIR: {
        const struct fuse_mkdir_in* c = in; name = (const char*)(c + 1); e = child(f, h->nodeid, name) ? EEXIST : 0;
        if (!e && !(m = add(f, h->nodeid, name, S_IFDIR | (c->mode & ~c->umask & 07777), 0, 0, 0))) e = ENOSPC;
        if (!e) enter(f, m, &made.entry);
        reply(f, h, e, &made.entry, sizeof(made.entry)); break;
    }
    case FUSE_UNLINK: case FUSE_RMDIR:
        m = child(f, h->nodeid, name); if (!m) e = ENOENT;
        for (unsigned i = 1; m && i < f->nodes; i++) if (f->node[i].parent == id(f, m)) e = ENOTEMPTY;
        if (!e) { m->parent = 0; m->links = 0; }
        reply(f, h, e, NULL, 0); break;
    case FUSE_RENAME: {
        const struct fuse_rename_in* c = in; name = (const char*)(c + 1); const char* to = name + strlen(name) + 1;
        if (!(m = child(f, h->nodeid, name))) { reply(f, h, ENOENT, NULL, 0); break; }
        struct node* old = child(f, c->newdir, to); if (old && old != m) { old->parent = 0; old->links = 0; }
        m->parent = c->newdir; strcpy(m->name, to); reply(f, h, 0, NULL, 0); break;
    }
    case FUSE_READ: {
        const struct fuse_read_in* c = in; if (f->handle[c->fh % HANDLES] != h->nodeid) { f->wrong++; reply(f, h, EBADF, NULL, 0); break; }
        uint64_t size = c->offset < n->size ? n->size - c->offset : 0; if (size > c->size) size = c->size;
        reply(f, h, 0, bytes(f, n) + c->offset, size); break;
    }
    case FUSE_WRITE: {
        const struct fuse_write_in* c = in; struct fuse_write_out o = {.size = c->size};
        if (f->handle[c->fh % HANDLES] != h->nodeid) { f->wrong++; e = EBADF; } else if (c->offset + c->size > n->room) e = ENOSPC;
        if (!e) { if (c->offset + c->size > n->size) resize(f, n, c->offset + c->size); memcpy(bytes(f, n) + c->offset, c + 1, c->size); }
        reply(f, h, e, &o, sizeof(o)); break;
    }
    case FUSE_READDIR: {
        const struct fuse_read_in* c = in; _Alignas(8) uint8_t out[4096]; size_t used = 0; if (f->handle[c->fh % HANDLES] != h->nodeid) f->wrong++;
        for (uint64_t i = c->offset; i < f->nodes + 1; i++) {   /* the offset after entry i is i + 1: ".", "..", then the nodes from the second on */
            struct node* x = i < 2 ? n : &f->node[i - 1]; const char* text = i == 0 ? "." : i == 1 ? ".." : x->name;
            if (i >= 2 && x->parent != h->nodeid) continue;
            size_t length = strlen(text), size = (24 + length + 7) & ~7ULL; if (used + size > sizeof(out) || used + size > c->size) break;
            struct fuse_dirent* d = (void*)(out + used); memset(d, 0, size);
            d->ino = id(f, x); d->off = i + 1; d->namelen = (uint32_t)length; d->type = x->mode >> 12; memcpy(d->name, text, length); used += size;
        }
        reply(f, h, 0, out, used); break;
    }
    case FUSE_RELEASE: case FUSE_RELEASEDIR: {
        const struct fuse_release_in* c = in; if (f->handle[c->fh % HANDLES] != h->nodeid) f->wrong++; else f->closes++;
        f->handle[c->fh % HANDLES] = 0; reply(f, h, 0, NULL, 0); break;
    }
    case FUSE_FLUSH: case FUSE_FSYNC: case FUSE_FSYNCDIR: if (f->handle[((const struct fuse_fsync_in*)in)->fh % HANDLES] != h->nodeid) f->wrong++; reply(f, h, 0, NULL, 0); break;
    case FUSE_STATFS: { struct fuse_statfs_out o = {.st = {.blocks = 10000, .bfree = 5000, .bavail = 5000, .files = NODES, .ffree = NODES - f->nodes, .bsize = 4096, .namelen = 255, .frsize = 4096}}; reply(f, h, 0, &o, sizeof(o)); break; }
    default: reply(f, h, ENOSYS, NULL, 0);
    }
    pthread_mutex_unlock(&f->lock);
}
static void* daemon_main(void* argument) {
    struct fs* f = argument; uint8_t* request = malloc(REQUEST); if (!request) return NULL;
    for (;;) {
        ssize_t size = read(f->dev, request, REQUEST); if (size < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (size < (ssize_t)sizeof(struct fuse_in_header)) break;   /* ENODEV: unmounted */
        const struct fuse_in_header* h = (const void*)request; unsigned op = h->opcode < 64 ? h->opcode : 0; struct node* n = get(f, h->nodeid);
        bool knobs = op != FUSE_FORGET && (f->everything || (op == FUSE_LOOKUP ? !strncmp((const char*)(h + 1), "slow", 4) : n && n->slow));
        pthread_mutex_lock(&f->lock);
        bool keep = knobs && f->hang[op] && f->held < KEPT && f->used + (uint64_t)size + 4096 <= POOL;
        if (keep) { memcpy(f->pool + f->used, request, (size_t)size); f->kept[f->held] = f->used; f->used += ((uint64_t)size + 4095) & ~4095ULL; f->held++; }
        pthread_mutex_unlock(&f->lock); if (keep) continue;
        if (knobs && f->delay[op]) pause_ms(f->delay[op]);
        if (knobs && f->error[op]) { f->count[op]++; reply(f, h, f->error[op], NULL, 0); } else answer(f, request);
        if (op == FUSE_UNLINK && f->pause_after_unlink) pause_ms(250);
    }
    free(request); return NULL;
}
static void release(struct fs* f) {
    pthread_mutex_lock(&f->lock); for (unsigned i = 0; i < 64; i++) f->hang[i] = 0; pthread_mutex_unlock(&f->lock);
    for (int i = 0; i < f->held; i++) answer(f, f->pool + f->kept[i]);
    f->held = 0;
}
static void let_go(struct fs* f) { if (!f->apart) release(f); else { f->command = 1; CHECK(WAIT(!f->command, 10000)); } }   /* everything that hangs is answered now */
static void hang_all(struct fs* f, bool everything) { f->everything = everything; for (unsigned i = 0; i < 64; i++) f->hang[i] = 1; }
static struct fs* make(const char* tag) {
    struct fs* f = mmap(NULL, sizeof(*f) + POOL, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); NEED(f != MAP_FAILED);
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED); pthread_mutex_init(&f->lock, &a);
    snprintf(f->point, sizeof(f->point), "/tmp/fuse-%s-%s", testing, tag); f->valid = 1; f->nodes = 1;
    f->node[0].mode = S_IFDIR | 0755; f->node[0].links = 2; f->node[0].mtime = 1700000000;
    NEED(!mkdir(f->point, 0755) || errno == EEXIST); return f;
}
static void start(struct fs* f, const char* more) {
    f->dev = open("/dev/fuse", O_RDWR | O_CLOEXEC); NEED(f->dev >= 0); sigset_t all, was; sigfillset(&all); pthread_sigmask(SIG_SETMASK, &all, &was);   /* signals are for the users */
    for (unsigned i = 0; i < (f->pause_after_unlink ? 1u : DAEMONS); i++) NEED(!pthread_create(&f->threads[i], NULL, daemon_main, f));
    pthread_sigmask(SIG_SETMASK, &was, NULL);
    char options[160]; snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%u,group_id=%u%s", f->dev, f->uid, f->uid, more);
    NEED(!mount("test", f->point, "fuse.test", MS_NOSUID | MS_NODEV, options));
}
static pid_t start_apart(struct fs* f) {   /* the daemon as a process of its own */
    f->apart = true; pid_t p = fork(); NEED(p >= 0);
    if (!p) { start(f, ""); f->ready = 1; for (;;) { if (f->command) { release(f); f->command = 0; } pause_ms(5); } }
    NEED(WAIT(f->ready, 20000)); f->ready = 0; return p;
}
static void ended(struct fs* f) {   /* unmounted: the daemon's threads end, and it has got everything back */
    for (unsigned i = 0; i < (f->pause_after_unlink ? 1u : DAEMONS); i++) pthread_join(f->threads[i], NULL);
    close(f->dev); CHECK(!f->wrong); if (!WAIT(f->opens == f->closes, 1000)) { dprintf(1, "[64] FUSE FAIL %s: %d handles opened, %d released\n", testing, f->opens, f->closes); failures++; }
}
static void stop(struct fs* f) { bool ok = !umount2(f->point, 0); CHECK(ok); if (!ok) NEED(!umount2(f->point, MNT_FORCE)); ended(f); }
static void drop(struct fs* f) { CHECK(!rmdir(f->point)); munmap(f, sizeof(*f) + POOL); }

/* ---------------- its users ---------------- */
static const char* at(struct fs* f, const char* name) { static _Thread_local char text[8][700]; static _Thread_local unsigned next; char* p = text[next++ % 8]; snprintf(p, 700, "%s/%s", f->point, name); return p; }
static pid_t user(struct fs* f, void (*work)(struct fs*, int), int argument) {
    pid_t p = fork(); NEED(p >= 0); if (p) return p;
    if (!f->apart) close(f->dev);
    failures = 0; work(f, argument); _exit(failures != 0);
}
static bool ends(pid_t p, int want, int ms) {   /* want: its exit code, or minus the signal it dies by */
    int status = 0; pid_t r = 0; if (!WAIT((r = waitpid(p, &status, WNOHANG)) != 0, ms)) return false;
    bool ok = r == p && (want < 0 ? WIFSIGNALED(status) && WTERMSIG(status) == -want : WIFEXITED(status) && WEXITSTATUS(status) == want);
    if (!ok) dprintf(1, "[64] FUSE NOTE %s: process %d ended with status 0x%x, not %d\n", testing, p, status, want);
    return ok;
}
static bool mounted(const char* point) {
    static char text[65536]; int fd = open("/proc/self/mounts", O_RDONLY); size_t used = 0; ssize_t n;
    while (fd >= 0 && used < sizeof(text) - 1 && (n = read(fd, text + used, sizeof(text) - 1 - used)) > 0) used += (size_t)n;
    text[used] = 0; if (fd >= 0) close(fd);
    char want[100]; snprintf(want, sizeof(want), " %s ", point); return strstr(text, want) != NULL;
}
static int names(const char* path, char* all, size_t room) {   /* the number of entries without . and .. */
    DIR* d = opendir(path); int count = 0; if (!d) return -1;
    all[0] = 0; errno = 0; for (struct dirent* e; (e = readdir(d));) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { count++; if (strlen(all) + strlen(e->d_name) + 2 < room) { strcat(all, e->d_name); strcat(all, " "); } }
    if (errno) count = -1;
    closedir(d); return count;
}
static uint8_t* map_file(const char* path, size_t size, int prot, int flags) {
    int fd = open(path, prot & PROT_WRITE ? O_RDWR : O_RDONLY); NEED(fd >= 0); uint8_t* m = mmap(NULL, size, prot, flags, fd, 0); NEED(m != MAP_FAILED); close(fd); return m;
}

static int peek(const void* p) { return *(const volatile uint8_t*)p; }
static void store(struct fs* f, int how) {   /* stays until it is killed: munmap and exit would wait until its data is written */
    (void)how; map_file(at(f, "two"), 4096, PROT_READ | PROT_WRITE, MAP_SHARED)[1000] = 99; f->ready = f->ready + 1; for (;;) pause();
}

/* ---------------- plain use: read, write, mmap, msync, names; also as another user in a mount namespace ---------------- */
static uint8_t data[200000];
static void use(struct fs* f) {
    struct node* big = put(f, 1, "big", S_IFREG | 0644, 100000, 1); struct stat st; struct statfs fs; char list[200]; (void)big;
    int fd = open(at(f, "big"), O_RDONLY); NEED(fd >= 0); size_t done = 0; memset(data, 0, sizeof(data));
    for (ssize_t n; (n = read(fd, data + done, 7001)) > 0;) done += (size_t)n;
    CHECK(done == 100000 && patterned(data, 1, 0, 100000)); CHECK(pread(fd, data, 10, 100000) == 0); close(fd);
    uint8_t* map = map_file(at(f, "big"), 100000, PROT_READ, MAP_PRIVATE); CHECK(patterned(map, 1, 0, 100000)); munmap(map, 100000);
    CHECK(stat(at(f, "none"), &st) == -1 && errno == ENOENT); CHECK(!statfs(f->point, &fs) && fs.f_type == 0x65735546 && fs.f_blocks == 10000);

    fd = open(at(f, "new"), O_CREAT | O_EXCL | O_RDWR, 0640); NEED(fd >= 0); for (unsigned i = 0; i < 60000; i++) data[i] = pattern(2, i);
    for (done = 0; done < 60000; done += 7500) CHECK(write(fd, data + done, 7500) == 7500);
    struct node* n = child(f, 1, "new"); NEED(n); CHECK((n->mode & 07777) == 0640 && n->size == 60000 && !memcmp(bytes(f, n), data, 60000));   /* write(2) goes through */
    CHECK(!fsync(fd) && f->count[FUSE_FSYNC]); CHECK(!fstat(fd, &st) && st.st_size == 60000 && st.st_uid == f->uid);
    memset(data + 4000, 7, 5000); CHECK(pwrite(fd, data + 4000, 5000, 4000) == 5000);
    map = mmap(NULL, 60000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); NEED(map != MAP_FAILED); CHECK(!memcmp(map, data, 60000));
    for (int round = 0; round < 2; round++) {   /* the second time the clean pages must notice the stores */
        memset(map + 10000 + round, 9 + round, 30000); memset(data + 10000 + round, 9 + round, 30000);
        CHECK(!msync(map, 60000, MS_SYNC) && n->size == 60000 && !memcmp(bytes(f, n), data, 60000));
    }
    munmap(map, 60000);
    CHECK(!ftruncate(fd, 5000) && n->size == 5000); CHECK(!ftruncate(fd, 9000) && n->size == 9000); memset(data + 5000, 0, 4000);
    uint8_t back[9000]; CHECK(pread(fd, back, 9000, 0) == 9000 && !memcmp(back, data, 9000) && !memcmp(bytes(f, n), data, 9000)); CHECK(!close(fd));

    CHECK(!mkdir(at(f, "d"), 0755)); CHECK((fd = open(at(f, "d/x"), O_CREAT | O_WRONLY, 0600)) >= 0 && write(fd, "x", 1) == 1); close(fd);
    CHECK(!rename(at(f, "d/x"), at(f, "d/y"))); CHECK(names(at(f, "d"), list, sizeof(list)) == 1 && !strcmp(list, "y ")); CHECK(names(f->point, list, sizeof(list)) == 3);
    CHECK(rmdir(at(f, "d")) == -1); fd = open(at(f, "d/y"), O_RDONLY); CHECK(fd >= 0 && read(fd, back, 9) == 1); CHECK(!unlink(at(f, "d/y")));
    CHECK(pread(fd, back, 9, 0) == 1 && back[0] == 'x' && !fstat(fd, &st) && !st.st_nlink); close(fd); CHECK(!rmdir(at(f, "d")));
}
static void again(struct fs* f) {   /* what `use` left behind, read from the daemon by a new mount */
    uint8_t* map = map_file(at(f, "big"), 100000, PROT_READ, MAP_SHARED); CHECK(patterned(map, 1, 0, 100000)); munmap(map, 100000);
    int fd = open(at(f, "new"), O_RDONLY); struct stat st; memset(data + 20000, 0, 9000); CHECK(fd >= 0 && !fstat(fd, &st) && st.st_size == 9000 && read(fd, data + 20000, 20000) == 9000 && !memcmp(data, data + 20000, 9000)); close(fd);
}
static void case_files(void) { struct fs* f = make("a"); start(f, ""); use(f); stop(f); start(f, ""); again(f); stop(f); drop(f); }

/* Stores into a mapping, and nobody calls msync: the kernel writes them back after a few seconds. */
static void case_background(void) {
    struct fs* f = make("a"); struct node *a = put(f, 1, "a", S_IFREG | 0600, 12288, 3), *b = put(f, 1, "b", S_IFREG | 0600, 12288, 4); start(f, "");
    uint8_t *m = map_file(at(f, "a"), 12288, PROT_READ | PROT_WRITE, MAP_SHARED), *k = map_file(at(f, "b"), 12288, PROT_READ | PROT_WRITE, MAP_SHARED);
    memset(m + 5000, 1, 100); memset(k + 9000, 2, 100); munmap(k, 12288);   /* one stays mapped, of the other only the cache is left */
    CHECK(WAIT(bytes(f, a)[5099] == 1 && bytes(f, b)[9099] == 2, 30000)); memset(m + 7000, 5, 100);
    munmap(m, 12288); stop(f); CHECK(bytes(f, a)[7099] == 5 && patterned(bytes(f, a), 3, 0, 5000)); drop(f);
}

/* ---------------- signals while the daemon takes its time ---------------- */
static volatile sig_atomic_t alarms;
static void on_alarm(int number) { (void)number; alarms++; }
static void waiting(struct fs* f, int how) {   /* does not come back: slow0..slow3 */
    char name[8] = "slow0"; name[4] = (char)('0' + how); uint8_t b[100]; struct stat st;
    if (how == 0) { int fd = open(at(f, name), O_RDONLY); if (fd >= 0 && read(fd, b, 100)) _exit(3); }
    if (how == 1) { peek(map_file(at(f, name), 4096, PROT_READ, MAP_SHARED)); _exit(3); }
    if (how == 2) { stat(at(f, "slow-name"), &st); _exit(3); }
    if (how == 3) { int fd = open(at(f, name), O_RDWR); if (fd >= 0 && pwrite(fd, b, 100, 4096)) _exit(3); }
}
static void case_signals(void) {
    struct fs* f = make("a"); for (int i = 0; i < 4; i++) { char name[8] = "slow0"; name[4] = (char)('0' + i); put(f, 1, name, S_IFREG | 0600, 4096, 5); }
    put(f, 1, "slow-read", S_IFREG | 0600, 20000, 6); put(f, 1, "slow-map", S_IFREG | 0600, 20000, 7); start(f, "");
    struct sigaction s = {.sa_handler = on_alarm}; sigaction(SIGALRM, &s, NULL); struct itimerval t = {{0, 40000}, {0, 40000}}; f->delay[FUSE_READ] = f->delay[FUSE_LOOKUP] = 300;
    setitimer(ITIMER_REAL, &t, NULL);   /* handled ones: the call waits for the answer, then the handler has run */
    int fd = open(at(f, "slow-read"), O_RDONLY); CHECK(fd >= 0); CHECK(read(fd, data, 20000) == 20000 && patterned(data, 6, 0, 20000)); CHECK(alarms > 0); close(fd);
    alarms = 0; uint8_t* m = map_file(at(f, "slow-map"), 20000, PROT_READ, MAP_SHARED); CHECK(patterned(m, 7, 0, 20000)); CHECK(alarms > 0); munmap(m, 20000);
    memset(&t, 0, sizeof(t)); setitimer(ITIMER_REAL, &t, NULL); f->delay[FUSE_READ] = f->delay[FUSE_LOOKUP] = 0;
    f->hang[FUSE_READ] = f->hang[FUSE_WRITE] = 1; pid_t p[4];   /* fatal ones: the process ends without the answer */
    for (int i = 0; i < 4; i++) { if (i == 2) { CHECK(WAIT(f->held == 2, 20000)); f->hang[FUSE_LOOKUP] = 1; } if (i == 3) { CHECK(WAIT(f->held == 3, 20000)); f->hang[FUSE_LOOKUP] = 0; } p[i] = user(f, waiting, i); }
    CHECK(WAIT(f->held == 4, 20000));
    for (int i = 0; i < 4; i++) { int number = i & 1 ? SIGTERM : SIGKILL; kill(p[i], number); CHECK(ends(p[i], -number, 10000)); }
    let_go(f);   /* the late answers go nowhere */
    m = map_file(at(f, "slow1"), 4096, PROT_READ, MAP_SHARED); CHECK(patterned(m, 5, 0, 4096)); munmap(m, 4096);
    stop(f); drop(f);
}

/* ---------------- errors from the daemon ---------------- */
static void touch(struct fs* f, int how) { (void)how; peek(map_file(at(f, "slow-bad"), 4096, PROT_READ, MAP_SHARED)); _exit(3); }
static pthread_barrier_t together;
struct closing { int fd, result, error; };
static void* close_it(void* argument) { struct closing* c = argument; pthread_barrier_wait(&together); c->result = close(c->fd); c->error = errno; return NULL; }
static volatile bool churning;
static void* churn(void* argument) { (void)argument; while (churning) { int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC); if (fd >= 0) close(fd); } return NULL; }
static void exec_with_errors(struct fs* f, int how) {   /* the close-on-exec files have an error each to report */
    (void)how; for (int i = 0; i < 3; i++) { int fd = open(at(f, i == 0 ? "slow-x" : i == 1 ? "slow-y" : "slow-z"), O_RDWR | O_CLOEXEC); CHECK(fd >= 0); CHECK(write(fd, "lost", 4) == -1 && errno == EIO); }
    f->delay[FUSE_WRITE] = 50; char* arguments[] = {"fuse64", "exit42", NULL}; execv("/proc/self/exe", arguments); _exit(5);
}
static void case_errors(void) {
    struct fs* f = make("a"); put(f, 1, "slow-bad", S_IFREG | 0600, 4096, 8); struct node* n = put(f, 1, "slow-full", S_IFREG | 0600, 4096, 9);
    put(f, 1, "slow-x", S_IFREG | 0600, 4096, 1); put(f, 1, "slow-y", S_IFREG | 0600, 4096, 1); put(f, 1, "slow-z", S_IFREG | 0600, 4096, 1); start(f, "");
    int fd = open(at(f, "slow-bad"), O_RDONLY); CHECK(fd >= 0); f->error[FUSE_READ] = EIO;
    CHECK(read(fd, data, 100) == -1 && errno == EIO); CHECK(ends(user(f, touch, 0), -SIGBUS, 20000));
    f->error[FUSE_READ] = 0; CHECK(read(fd, data, 4096) == 4096 && patterned(data, 8, 0, 4096)); close(fd);
    f->error[FUSE_OPEN] = f->error[FUSE_ACCESS] = EACCES; CHECK(open(at(f, "slow-bad"), O_RDONLY) == -1 && errno == EACCES);   /* it decides about every open, not only about the first */
    CHECK(access(at(f, "slow-bad"), R_OK) == -1 && errno == EACCES); f->error[FUSE_OPEN] = f->error[FUSE_ACCESS] = 0; CHECK(!access(at(f, "slow-bad"), R_OK));   /* (ENOSYS now: no opinion) */
    struct stat st; f->error[FUSE_LOOKUP] = EIO; CHECK(stat(at(f, "slow-none"), &st) == -1 && errno == EIO); f->error[FUSE_LOOKUP] = EACCES; CHECK(open(at(f, "slow-none"), O_CREAT | O_RDWR, 0600) == -1 && errno == EACCES);
    f->error[FUSE_LOOKUP] = 0; CHECK(stat(at(f, "slow-none"), &st) == -1 && errno == ENOENT);   /* only that is "no such file" */
    for (int error = EIO; error; error = error == EIO ? ENOSPC : 0) {   /* write, fsync and close report it; the data is kept and written once that works */
        fd = open(at(f, "slow-full"), O_RDWR); CHECK(fd >= 0); f->error[FUSE_WRITE] = error; memset(data, error, 100);
        CHECK(pwrite(fd, data, 100, 50) == -1 && errno == error); CHECK(fsync(fd) == -1 && errno == error); CHECK(close(fd) == -1 && errno == error); CHECK(close(fd) == -1 && errno == EBADF);
        CHECK(bytes(f, n)[50] != error); f->error[FUSE_WRITE] = 0; fd = open(at(f, "slow-full"), O_RDWR); CHECK(!fsync(fd)); CHECK(!memcmp(bytes(f, n) + 50, data, 100)); CHECK(!close(fd));
    }
    pthread_t t[3]; pthread_barrier_init(&together, NULL, 2); churning = true; NEED(!pthread_create(&t[2], NULL, churn, NULL));
    for (int round = 0; round < 6; round++) {   /* two threads close one number, and the first of them waits for the daemon's error */
        f->error[FUSE_WRITE] = EIO; f->delay[FUSE_WRITE] = 0; struct closing c[2]; fd = open(at(f, "slow-full"), O_RDWR); CHECK(fd >= 0); CHECK(write(fd, "z", 1) == -1); f->delay[FUSE_WRITE] = 30;
        for (int i = 0; i < 2; i++) { c[i].fd = fd; NEED(!pthread_create(&t[i], NULL, close_it, &c[i])); }
        for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
        int first = c[0].error == EIO ? 0 : 1; CHECK(c[first].result == -1 && c[first].error == EIO && (c[!first].result == 0 || c[!first].error == EBADF));   /* (the number may be churn's by then) */
    }
    f->delay[FUSE_WRITE] = 0; CHECK(ends(user(f, exec_with_errors, 0), 42, 20000)); churning = false; pthread_join(t[2], NULL);
    f->error[FUSE_WRITE] = f->delay[FUSE_WRITE] = 0; stop(f); CHECK(bytes(f, n)[0] == 'z'); drop(f);
}

/* ---------------- another thread cuts, closes or unmaps the file that a call waits for ---------------- */
struct reading { int fd; ssize_t result; };
static void* read_it(void* argument) { struct reading* r = argument; r->result = read(r->fd, data, 150000); return NULL; }
static void* look(void* m) { return (void*)(uintptr_t)peek(m); }
static void unmap_under(struct fs* f, int how) {
    (void)how; uint8_t* m = map_file(at(f, "slow-map"), 4096, PROT_READ, MAP_SHARED); f->hang[FUSE_READ] = 1; pthread_t t;
    NEED(!pthread_create(&t, NULL, look, m)); CHECK(WAIT(f->held == 1, 20000)); munmap(m, 4096); f->ready = 1; pthread_join(t, NULL); _exit(3);
}
static void case_cut(void) {
    struct fs* f = make("a"); struct node* n = put(f, 1, "slow-long", S_IFREG | 0600, 150000, 10); put(f, 1, "slow-map", S_IFREG | 0600, 4096, 11); start(f, "");
    for (int round = 0; round < 2; round++) {
        struct reading r = {open(at(f, "slow-long"), O_RDONLY), 0}; int other = open(at(f, "slow-long"), O_RDWR); CHECK(r.fd >= 0 && other >= 0); pthread_t t;
        f->hang[FUSE_READ] = 1; memset(data, 0, sizeof(data)); NEED(!pthread_create(&t, NULL, read_it, &r)); CHECK(WAIT(f->held == 1, 20000));
        if (!round) CHECK(!close(r.fd)); else CHECK(!ftruncate(other, 1000));
        let_go(f); pthread_join(t, NULL); CHECK(r.result == (round ? 1000 : 150000) && patterned(data, 10, 0, (uint64_t)(r.result > 0 ? r.result : 0)));
        if (round) { CHECK(n->size == 1000); close(r.fd); }
        close(other); if (!round) { stop(f); start(f, ""); }   /* nothing cached for the second round */
    }
    pid_t p = user(f, unmap_under, 0); CHECK(WAIT(f->ready, 20000)); let_go(f); CHECK(ends(p, -SIGSEGV, 20000));
    stop(f); drop(f);
}

/* ---------------- a system call's own buffers lie in a mapped file that only the daemon has so far ---------------- */
static struct node* cold_node; static uint8_t* colds[64];
static uint8_t* cold(struct fs* f, const void* content, size_t size) {
    static unsigned number; char name[24]; snprintf(name, sizeof(name), "slow-page%u", number); NEED(number < 64); cold_node = put(f, 1, name, S_IFREG | 0600, 4096, 20 + number);
    if (size) memcpy(bytes(f, cold_node), content, size);
    return colds[number++] = map_file(at(f, name), 4096, PROT_READ | PROT_WRITE, MAP_SHARED);
}
static int descriptors(void) { int count = 0; for (int i = 0; i < 512; i++) if (fcntl(i, F_GETFD) != -1) count++; return count; }
static long futex(void* word, int operation, uint32_t value, const struct timespec* limit) { return syscall(SYS_futex, word, operation, value, limit, NULL, 0); }
struct sleeper { void* word; uint32_t value; long result; };
static void* sleep_on(void* argument) { struct sleeper* s = argument; s->result = futex(s->word, FUTEX_WAIT, s->value, NULL); return NULL; }
static void case_buffers(void) {
    struct fs* f = make("a"); f->valid = 100; start(f, ""); f->delay[FUSE_READ] = 20; int p[2]; NEED(!pipe(p)); char text[4096]; struct stat st; struct node* n; uint8_t* m;
    CHECK(write(p[1], "0123456789", 10) == 10); m = cold(f, NULL, 0); struct node* first = n = cold_node;
    CHECK(read(p[0], m + 100, 64) == 10 && !memcmp(m + 100, "0123456789", 10) && patterned(m, n->seed, 0, 100) && patterned(m, n->seed, 110, 4096));
    m = cold(f, NULL, 0); CHECK(write(p[1], m, 4096) == 4096); CHECK(read(p[0], text, 4096) == 4096 && patterned((uint8_t*)text, cold_node->seed, 0, 4096));
    CHECK(write(p[1], "abcdefgh", 8) == 8); struct iovec v[2] = {{cold(f, NULL, 0) + 4093, 3}, {cold(f, NULL, 0) + 1, 100}}; m = cold(f, v, sizeof(v));   /* (and the list itself) */
    CHECK(readv(p[0], (struct iovec*)m, 2) == 8 && !memcmp(v[0].iov_base, "abc", 3) && !memcmp(v[1].iov_base, "defgh", 5));

    int s[2]; NEED(!socketpair(AF_UNIX, SOCK_DGRAM, 0, s)); int before = descriptors(); struct iovec one = {"datagram", 8};   /* a message, once and whole */
    union { char room[CMSG_SPACE(4)]; struct cmsghdr align; } control; struct msghdr h = {.msg_iov = &one, .msg_iovlen = 1, .msg_control = control.room, .msg_controllen = sizeof(control.room)};
    struct cmsghdr* c = CMSG_FIRSTHDR(&h); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(4); memcpy(CMSG_DATA(c), &p[0], 4); CHECK(sendmsg(s[0], &h, 0) == 8);
    m = cold(f, NULL, 0); one = (struct iovec){m + 50, 100}; uint8_t* k = cold(f, NULL, 0); h.msg_control = k; h.msg_controllen = 64; struct msghdr* header = (void*)cold(f, &h, sizeof(h));
    CHECK(recvmsg(s[1], header, 0) == 8 && !memcmp(m + 50, "datagram", 8)); int passed = -1; c = CMSG_FIRSTHDR(header); CHECK(c && c->cmsg_type == SCM_RIGHTS); if (c) memcpy(&passed, CMSG_DATA(c), 4);
    CHECK(!fstat(passed, &st) && S_ISFIFO(st.st_mode)); CHECK(descriptors() == before + 1); close(passed); CHECK(recvmsg(s[1], header, MSG_DONTWAIT) == -1 && errno == EAGAIN);

    int ep = epoll_create1(0); struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 77}; CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &event)); CHECK(write(p[1], "!", 1) == 1);
    struct epoll_event* got = (void*)(cold(f, NULL, 0) + 16); CHECK(epoll_wait(ep, got, 4, 10000) == 1 && got->data.u64 == 77 && got->events == EPOLLIN); CHECK(read(p[0], text, 9) == 1);
    before = descriptors(); int* pair = (int*)(cold(f, NULL, 0) + 8); CHECK(!pipe(pair) && descriptors() == before + 2 && write(pair[1], "p", 1) == 1 && read(pair[0], text, 9) == 1); close(pair[0]); close(pair[1]);

    struct timespec brief = {0, 50000000}; uint32_t value; m = cold(f, NULL, 0); memcpy(&value, bytes(f, cold_node), 4); CHECK(futex(m, FUTEX_WAIT, value, &brief) == -1 && errno == ETIMEDOUT);
    m = cold(f, NULL, 0); CHECK(futex(m, FUTEX_WAIT, value ^ 1, NULL) == -1 && errno == EAGAIN);
    struct sleeper z = {cold(f, NULL, 0), 0, -1}; memcpy(&z.value, bytes(f, cold_node), 4); pthread_t t; NEED(!pthread_create(&t, NULL, sleep_on, &z)); CHECK(WAIT(futex(z.word, FUTEX_WAKE, 1, NULL) == 1, 20000)); pthread_join(t, NULL); CHECK(!z.result);
    CHECK(!nanosleep((struct timespec*)cold(f, &brief, sizeof(brief)), NULL)); CHECK(!stat((char*)cold(f, "/tmp", 5), &st) && S_ISDIR(st.st_mode)); struct stat* where = (void*)cold(f, NULL, 0); CHECK(!stat("/tmp", where) && where->st_ino == st.st_ino);

    struct node *in = put(f, 1, "slow-in", S_IFREG | 0600, 40960, 12), *out = put(f, 1, "slow-out", S_IFREG | 0600, 10, 13); (void)in; int fd = open(at(f, "slow-in"), O_RDONLY), to = open(at(f, "slow-out"), O_RDWR);
    m = cold(f, NULL, 0); CHECK(pread(fd, m, 4096, 8192) == 4096 && patterned(m - 8192, 12, 8192, 12288));   /* from the daemon into the daemon's file */
    m = cold(f, NULL, 0); CHECK(pwrite(to, m, 4096, 0) == 4096 && patterned(bytes(f, out), cold_node->seed, 0, 4096)); close(fd); close(to); close(ep); close(s[0]); close(s[1]); close(p[0]); close(p[1]);
    for (unsigned i = 0; i < 64 && colds[i]; i++) munmap(colds[i], 4096);
    stop(f); CHECK(!memcmp(bytes(f, first) + 100, "0123456789", 10) && patterned(bytes(f, first), first->seed, 0, 100) && patterned(bytes(f, first), first->seed, 110, 4096)); drop(f);
}

/* ---------------- pid 1 ---------------- */
/* It is the desktop on a real system, one thread for every program, and no signal ends it: it waits two seconds for an answer,
 * and not at all while the daemon has not answered anything since. (main() runs this in its own process, which is pid 1.) */
static sigjmp_buf after_bus;
static void on_bus(int number) { (void)number; siglongjmp(after_bus, 1); }
static void first_process(void) {
    struct fs* f = make("a"); put(f, 1, "slow", S_IFREG | 0600, 12288, 9); start(f, ""); struct sigaction bus = {.sa_handler = on_bus}, was; sigaction(SIGBUS, &bus, &was);
    uint8_t *m = map_file(at(f, "slow"), 12288, PROT_READ, MAP_SHARED), b[16]; int fd = open(at(f, "slow"), O_RDONLY); CHECK(fd >= 0); f->hang[FUSE_READ] = 1;
    int64_t begun = now(); if (!sigsetjmp(after_bus, 1)) { peek(m); CHECK(!"a page came without an answer"); }
    int64_t took = now() - begun; if (took < 1900 || took > 10000) { dprintf(1, "[64] FUSE FAIL first: the page fault took %lld ms\n", (long long)took); failures++; }
    begun = now(); CHECK(pread(fd, b, 16, 8192) == -1 && errno != EINTR); CHECK(now() - begun < 1000);
    let_go(f); CHECK(WAIT(pread(fd, b, 16, 8192) == 16, 5000) && b[0] == pattern(9, 8192) && b[15] == pattern(9, 8207));   /* it answers again */
    close(fd); munmap(m, 12288); sigaction(SIGBUS, &was, NULL); stop(f); drop(f);
}

/* ---------------- umount -l under a waiting read and lookup; the end of such a mount when the daemon is silent ---------------- */
static void read_late(struct fs* f, int how) { (void)how; int fd = open(at(f, "slow-a"), O_RDONLY); CHECK(fd >= 0 && read(fd, data, 5000) == 4096 && patterned(data, 14, 0, 4096)); close(fd); }
static void stat_late(struct fs* f, int how) { (void)how; struct stat st; int r = stat(at(f, "slow-b"), &st); CHECK(!r || errno == ENOENT || errno == ENOTCONN || errno == EIO); }
static void detach(struct fs* f, int how) { int64_t begun = now(); CHECK(!umount2(f->point, how)); int64_t took = now() - begun; if (took > 20000) { dprintf(1, "[64] FUSE FAIL %s: umount2(%d) took %lld ms\n", testing, how, (long long)took); failures++; } }
static void case_detach(void) {
    struct fs* f = make("a"); put(f, 1, "slow-a", S_IFREG | 0600, 4096, 14); put(f, 1, "slow-b", S_IFREG | 0600, 4096, 15); start(f, "");
    f->hang[FUSE_READ] = 1; pid_t a = user(f, read_late, 0); CHECK(WAIT(f->held == 1, 20000)); f->hang[FUSE_LOOKUP] = 1; pid_t b = user(f, stat_late, 0); CHECK(WAIT(f->held == 2, 20000));
    detach(f, MNT_DETACH); CHECK(!mounted(f->point)); let_go(f); CHECK(ends(a, 0, 20000)); CHECK(ends(b, 0, 20000));
    CHECK(umount2(f->point, 0) == -1 && errno == EINVAL);   /* (the kernel ends a detached mount at the next call of that kind) */
    ended(f); drop(f);
    struct fs* g = make("b"); put(g, 1, "two", S_IFREG | 0600, 4096, 16); g->everything = g->hang[FUSE_WRITE] = 1; start(g, "");   /* dirty data, and no answer any more */
    a = user(g, store, 0); CHECK(WAIT(g->ready, 20000)); hang_all(g, true); kill(a, SIGKILL); CHECK(ends(a, -SIGKILL, 10000));
    CHECK(ends(user(g, detach, MNT_DETACH), 0, 40000)); CHECK(!mounted(g->point)); for (unsigned i = 0; i < DAEMONS; i++) pthread_join(g->threads[i], NULL); close(g->dev); drop(g);
}

/* ---------------- the daemon dies ---------------- */
static void read_dead(struct fs* f, int how) { (void)how; int fd = open(at(f, "slow-a"), O_RDONLY); CHECK(fd >= 0 && read(fd, data, 100) == -1); CHECK(read(fd, data, 100) == -1); close(fd); }
static void map_dead(struct fs* f, int how) { (void)how; peek(map_file(at(f, "slow-b"), 4096, PROT_READ, MAP_SHARED)); _exit(3); }
static void stat_dead(struct fs* f, int how) { (void)how; struct stat st; CHECK(stat(at(f, "slow-c"), &st) == -1); }
static void case_dead(void) {
    struct fs* f = make("a"); put(f, 1, "slow-a", S_IFREG | 0600, 4096, 17); put(f, 1, "slow-b", S_IFREG | 0600, 4096, 18); struct stat st; pid_t daemon = start_apart(f);
    f->hang[FUSE_READ] = 1; pid_t a = user(f, read_dead, 0), b = user(f, map_dead, 0); CHECK(WAIT(f->held == 2, 20000)); f->hang[FUSE_LOOKUP] = 1; pid_t c = user(f, stat_dead, 0); CHECK(WAIT(f->held == 3, 20000));
    kill(daemon, SIGKILL); CHECK(ends(daemon, -SIGKILL, 10000)); CHECK(ends(a, 0, 10000)); CHECK(ends(b, -SIGBUS, 10000)); CHECK(ends(c, 0, 10000));
    CHECK(stat(at(f, "x"), &st) == -1 && errno == ENOTCONN); CHECK(stat(f->point, &st) == -1 && errno == ENOTCONN); CHECK(mounted(f->point));
    CHECK(!chdir("/tmp") && !umount2(f->point + 5, UMOUNT_NOFOLLOW)); CHECK(!mounted(f->point)); drop(f);   /* as fusermount -u does it */
}

/* ---------------- the daemon never answers; another one does ---------------- */
#define STUCK 11
static void stuck(struct fs* f, int what) {
    int fd = open(at(f, "one"), O_RDWR), two = open(at(f, "two"), O_RDWR), d = open(f->point, O_RDONLY | O_DIRECTORY); CHECK(fd >= 0 && two >= 0 && d >= 0); struct stat st; struct statfs fs; char b[2000];
    CHECK(pread(two, b, 100, 0) == 100); const uint8_t* m = map_file(at(f, "map"), 4096, PROT_READ, MAP_SHARED);
    __atomic_add_fetch(&f->ready, 1, __ATOMIC_SEQ_CST); WAIT(f->hang[63], 30000); long r = -1;   /* (hang_all sets that one last) */
    switch (what) {
    case 0: r = stat(at(f, "nothing"), &st); break;
    case 1: r = read(fd, b, 100); break;
    case 2: r = pwrite(two, "w", 1, 0); break;      /* the page is there: hangs in WRITE */
    case 3: r = peek(m); break;
    case 4: r = syscall(SYS_getdents64, d, b, sizeof(b)); break;
    case 5: r = fstatfs(fd, &fs); break;
    case 6: r = unlink(at(f, "three")); break;
    case 7: r = rename(at(f, "four"), at(f, "five")); break;
    case 8: r = mkdir(at(f, "six"), 0700); break;
    case 9: r = open(at(f, "seven"), O_CREAT | O_WRONLY, 0600); break;
    case 10: r = truncate(at(f, "four"), 10); break;
    }
    dprintf(1, "[64] FUSE NOTE %s: call %d came back with %ld\n", testing, what, r); _exit(3);
}
static void sync_all(struct fs* f, int how) { (void)f; (void)how; sync(); }
static void quick(struct fs* f, int round) {   /* a daemon that works */
    char name[16]; snprintf(name, sizeof(name), "q%d", round); int fd = open(at(f, name), O_CREAT | O_RDWR, 0600); CHECK(fd >= 0); for (int i = 0; i < 5000; i++) data[i] = pattern(30, (uint64_t)i);
    CHECK(write(fd, data, 5000) == 5000 && !fsync(fd)); uint8_t* m = mmap(NULL, 5000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); NEED(m != MAP_FAILED); CHECK(patterned(m, 30, 0, 5000)); m[4500] = 1; CHECK(!msync(m, 5000, MS_SYNC));
    struct node* n = child(f, 1, name); CHECK(n && n->size == 5000 && bytes(f, n)[4500] == 1); munmap(m, 5000); CHECK(!close(fd) && !unlink(at(f, name)));
}
static void case_hanging(void) {
    struct fs *a = make("a"), *b = make("b"); a->valid = 1000; put(a, 1, "one", S_IFREG | 0600, 4096, 1); struct node* two = put(a, 1, "two", S_IFREG | 0600, 4096, 2); put(a, 1, "three", S_IFREG | 0600, 4096, 3); put(a, 1, "four", S_IFREG | 0600, 4096, 4); put(a, 1, "map", S_IFREG | 0600, 4096, 6);
    struct node* other = put(b, 1, "mine", S_IFREG | 0600, 4096, 5); pid_t daemon = start_apart(a); start(b, ""); struct stat st; CHECK(!stat(at(a, "three"), &st) && !stat(at(a, "four"), &st));
    pid_t p[STUCK]; for (int i = 0; i < STUCK; i++) p[i] = user(a, stuck, i);
    CHECK(WAIT(a->ready == STUCK, 30000)); hang_all(a, true); CHECK(WAIT(a->held >= STUCK, 30000)); int before = failures;
    quick(b, 0); CHECK(ends(user(b, sync_all, 0), 0, 30000)); quick(b, 1); if (failures != before) dprintf(1, "[64] FUSE NOTE %s: beside a daemon that hangs\n", testing);
    for (int i = 0; i < STUCK; i++) { CHECK(!waitpid(p[i], NULL, WNOHANG)); kill(p[i], SIGKILL); }
    for (int i = 0; i < STUCK; i++) if (!ends(p[i], -SIGKILL, 10000)) { dprintf(1, "[64] FUSE FAIL %s: call %d cannot be killed\n", testing, i); failures++; }
    let_go(a); a->everything = 0; CHECK(ends(user(a, quick, 2), 0, 20000));   /* it works again */

    a->everything = 1; a->hang[FUSE_WRITE] = 1;   /* only its WRITE hangs: neither the other daemon's data nor sync(2) wait for that */
    pid_t w = user(a, store, 0); uint8_t* k = map_file(at(b, "mine"), 4096, PROT_READ | PROT_WRITE, MAP_SHARED); CHECK(WAIT(a->held == 1, 30000));
    k[1000] = 98; CHECK(WAIT(bytes(b, other)[1000] == 98, 30000)); CHECK(ends(user(b, sync_all, 0), 0, 30000)); munmap(k, 4096);
    struct fs* c = make("c"); start(c, ""); quick(c, 0); stop(c); drop(c); kill(w, SIGKILL); CHECK(ends(w, -SIGKILL, 10000));
    pid_t u = user(a, detach, 0); pause_ms(300); CHECK(!waitpid(u, NULL, WNOHANG)); kill(u, SIGKILL); CHECK(ends(u, -SIGKILL, 10000));   /* a killed umount leaves the mount and what is not written yet */
    CHECK(mounted(a->point)); let_go(a); int fd = open(at(a, "two"), O_RDWR); CHECK(fd >= 0 && !fsync(fd) && bytes(a, two)[1000] == 99); close(fd);

    a->ready = 0; u = user(a, stuck, 1); CHECK(WAIT(a->ready == 1, 20000)); hang_all(a, true); CHECK(WAIT(a->held >= 1, 20000));   /* umount -f: whoever waits gets an error */
    CHECK(ends(user(a, detach, MNT_FORCE), 0, 20000)); CHECK(ends(u, 3, 10000)); CHECK(!mounted(a->point)); kill(daemon, SIGKILL); CHECK(ends(daemon, -SIGKILL, 10000)); umount2(a->point, 0); drop(a);
    stop(b); drop(b);
    struct fs* d = make("d"); d->hang[FUSE_INIT] = d->everything = 1; start(d, ""); u = user(d, stat_late, 0); pause_ms(200); CHECK(!waitpid(u, NULL, WNOHANG)); kill(u, SIGKILL); CHECK(ends(u, -SIGKILL, 10000));   /* not even INIT */
    CHECK(!umount2(d->point, 0)); for (unsigned i = 0; i < DAEMONS; i++) pthread_join(d->threads[i], NULL); close(d->dev); drop(d);
}

/* ---------------- many small files ---------------- */
#define SMALL 240
static size_t small_size(int i) { return (size_t)(i * 37 % 5000 + 1); }
static void small_make(struct fs* f, int who) {
    for (int i = who; i < SMALL; i += 4) {
        char name[16]; snprintf(name, sizeof(name), "s%03d", i); int fd = open(at(f, name), O_CREAT | O_EXCL | O_WRONLY, 0600); for (size_t k = 0; k < small_size(i); k++) data[k] = pattern((unsigned)i, k);
        CHECK(fd >= 0 && write(fd, data, small_size(i)) == (ssize_t)small_size(i) && !close(fd));
    }
}
static void small_check(struct fs* f, int who) {
    for (int i = who; i < SMALL; i += 4) {
        char name[16]; snprintf(name, sizeof(name), "s%03d", i); int fd = open(at(f, name), O_RDONLY);
        CHECK(fd >= 0 && read(fd, data, 6000) == (ssize_t)small_size(i) && patterned(data, (unsigned)i, 0, small_size(i))); close(fd); if (i % 3) CHECK(!unlink(at(f, name)));
    }
}
static void case_small(void) {
    struct fs* f = make("a"); start(f, ""); static char list[4096]; pid_t p[4];
    for (int i = 0; i < 4; i++) p[i] = user(f, small_make, i);
    for (int i = 0; i < 4; i++) CHECK(ends(p[i], 0, 60000));
    CHECK(names(f->point, list, sizeof(list)) == SMALL); stop(f); start(f, "");
    for (int i = 0; i < 4; i++) p[i] = user(f, small_check, i);
    for (int i = 0; i < 4; i++) CHECK(ends(p[i], 0, 60000));
    CHECK(names(f->point, list, sizeof(list)) == SMALL / 3); stop(f); drop(f);
}

/* ---------------- the daemon's files change behind the kernel's back ---------------- */
static void rename_long(struct fs* f, int how) { (void)how; char to[202]; memset(to, 'n', 200); to[200] = 0; CHECK(!rename(at(f, "d"), at(f, to))); }
static void case_changes(void) {
    struct fs* f = make("a"); f->valid = 0; struct node* a = put(f, 1, "a", S_IFREG | 0600, 6000, 40); start(f, ""); struct stat st; char list[700];
    int fd = open(at(f, "a"), O_RDWR); CHECK(fd >= 0 && pread(fd, data, 100, 0) == 100); uint8_t* m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); NEED(m != MAP_FAILED);
    strcpy(a->name, "a-old"); struct node* b = put(f, 1, "a", S_IFREG | 0600, 300, 41);   /* another file has the name now */
    CHECK(!stat(at(f, "a"), &st) && st.st_size == 300); m[10] = 1; CHECK(!fstat(fd, &st) && st.st_size == 6000); CHECK(!fchmod(fd, 0640) && (a->mode & 0777) == 0640 && (b->mode & 0777) == 0600);
    CHECK(pwrite(fd, "q", 1, 5000) == 1 && bytes(f, a)[5000] == 'q'); CHECK(!fsync(fd) && bytes(f, a)[10] == 1); munmap(m, 4096); CHECK(!close(fd));
    fd = open(at(f, "a"), O_RDWR); CHECK(fd >= 0 && pread(fd, data, 1000, 0) == 300 && patterned(data, 41, 0, 300)); b->parent = 0;   /* and now nothing has it */
    CHECK(stat(at(f, "a"), &st) == -1 && errno == ENOENT); CHECK(!fchmod(fd, 0600) && pwrite(fd, "r", 1, 0) == 1 && !fstat(fd, &st)); CHECK(!close(fd));

    struct node *c = put(f, 1, "c", S_IFREG | 0600, 4096, 42), *d = put(f, 1, "e", S_IFDIR | 0700, 0, 0); fd = open(at(f, "c"), O_RDWR); int dir = open(at(f, "e"), O_RDONLY | O_DIRECTORY); CHECK(fd >= 0 && dir >= 0);
    c->mode = S_IFDIR | 0700; d->mode = S_IFREG | 0600; CHECK(fstat(fd, &st) || S_ISREG(st.st_mode)); CHECK(fstat(dir, &st) || S_ISDIR(st.st_mode));   /* a file turned into a directory and the reverse: what is open keeps its type */
    CHECK(read(dir, data, 100) == -1); syscall(SYS_getdents64, dir, list, sizeof(list)); read(fd, data, 100); syscall(SYS_getdents64, fd, list, sizeof(list)); fsync(fd); fsync(dir); close(fd); close(dir);
    CHECK(!stat(at(f, "c"), &st) && S_ISDIR(st.st_mode)); CHECK(!stat(at(f, "e"), &st) && S_ISREG(st.st_mode)); fd = open(at(f, "e"), O_RDWR); CHECK(fd >= 0 && write(fd, "e", 1) == 1); close(fd);

    f->number = 7; put(f, 1, "x", S_IFREG | 0600, 4096, 43); put(f, 1, "y", S_IFREG | 0600, 4096, 44); fd = open(at(f, "x"), O_RDWR); int other = open(at(f, "y"), O_RDWR);   /* one inode number for all files, then another one */
    CHECK(read(fd, data, 4096) == 4096 && patterned(data, 43, 0, 4096)); CHECK(read(other, data, 4096) == 4096 && patterned(data, 44, 0, 4096)); f->number = 9;
    CHECK(!unlink(at(f, "x"))); f->number = 11; CHECK(!fchmod(other, 0600) && pwrite(fd, "x", 1, 0) == 1 && !fstat(fd, &st)); CHECK(!close(fd)); CHECK(pread(other, data, 100, 0) == 100 && patterned(data, 44, 0, 100)); close(other); f->number = 0;

    for (int round = 0; round < 2; round++) {   /* what a rename replaces is gone when the daemon looks for the last time (the first round counts how often it looks) */
        put(f, 1, "from", S_IFREG | 0600, 10, 45); put(f, 1, "victim", S_IFREG | 0600, 10, 46); fd = open(at(f, "victim"), O_RDONLY); CHECK(fd >= 0); strcpy(f->watch, "victim"); f->vanish = round ? f->watched : 0; f->watched = 0;
        CHECK(!rename(at(f, "from"), at(f, "victim"))); f->watch[0] = 0; CHECK(!round || f->watched == f->vanish); CHECK(pread(fd, data, 100, 0) == 10 && patterned(data, 46, 0, 10)); close(fd);
        CHECK(!stat(at(f, "victim"), &st) && st.st_size == 10 && !unlink(at(f, "victim")));
    }
    char deep[400] = "d"; memset(list, 'l', 150); list[150] = 0; uint64_t at_node = id(f, put(f, 1, "d", S_IFDIR | 0700, 0, 0));   /* a path that no longer fits after the rename */
    for (int i = 0; i < 2; i++) { at_node = id(f, put(f, at_node, list, S_IFDIR | 0700, 0, 0)); strcat(deep, "/"); strcat(deep, list); }
    put(f, at_node, "file", S_IFREG | 0600, 4096, 47); strcat(deep, "/file"); f->everything = 1; f->hang[FUSE_RENAME] = 1; pid_t p = user(f, rename_long, 0); CHECK(WAIT(f->held == 1, 20000));
    fd = open(at(f, deep), O_RDONLY); CHECK(fd >= 0); let_go(f); f->everything = 0; CHECK(ends(p, 0, 20000)); CHECK(read(fd, data, 4096) == 4096 && patterned(data, 47, 0, 4096)); snprintf(list, sizeof(list), "/proc/self/fd/%d", fd);
    CHECK(readlink(list, deep, sizeof(deep)) > 0); close(fd); stop(f); drop(f);
}

/* ---------------- an unlinked file whose RELEASE nobody answers: closing goes on, everywhere ---------------- */
static void close_many(struct fs* f, int how) { (void)f; for (int i = 0; i < 60; i++) { char name[40]; snprintf(name, sizeof(name), "/tmp/fuse-close-%d", how); int fd = open(name, O_CREAT | O_RDWR, 0600); CHECK(fd >= 0 && write(fd, "x", 1) == 1); CHECK(!unlink(name) && !close(fd)); } }
static void unlink_close(struct fs* f, int how) { char name[16]; snprintf(name, sizeof(name), "u%d", how); int fd = open(at(f, name), O_RDWR); CHECK(fd >= 0); if (how) CHECK(!unlink(at(f, name)));   /* (or before anything was read) */
    CHECK(read(fd, data, 10) == 10 && patterned(data, 50 + (unsigned)how, 0, 10) && pwrite(fd, "u", 1, 0) == 1); if (!how) CHECK(!unlink(at(f, name)));
    f->ready = f->ready + 1; WAIT(f->hang[FUSE_RELEASE], 20000); CHECK(!close(fd)); }
static void case_unlinked(void) {
    struct fs* f = make("a"); put(f, 1, "u0", S_IFREG | 0600, 4096, 50); put(f, 1, "u1", S_IFREG | 0600, 4096, 51); start(f, ""); pid_t p[4]; p[0] = user(f, unlink_close, 0); CHECK(WAIT(f->ready == 1, 20000)); p[1] = user(f, unlink_close, 1); CHECK(WAIT(f->ready == 2, 20000));
    f->everything = 1; f->hang[FUSE_FLUSH] = 1; f->hang[FUSE_RELEASE] = 1; CHECK(ends(p[0], 0, 20000)); CHECK(ends(p[1], 0, 20000)); p[2] = user(f, close_many, 2); p[3] = user(f, close_many, 3); CHECK(ends(p[2], 0, 30000)); CHECK(ends(p[3], 0, 30000));
    CHECK(WAIT(f->held >= 2, 20000)); let_go(f); f->everything = 0; stop(f); drop(f);
    /* A single reader pauses after answering UNLINK. A normal umount immediately
     * afterwards must still let it receive the asynchronous RELEASE. */
    f = make("drain"); f->pause_after_unlink = true; start(f, ""); quick(f, 0); stop(f); drop(f);
}

/* ---------------- other users and namespaces; a program that is served by the daemon ---------------- */
static void become(uint32_t who) { NEED(!setresgid(who, who, who) && !setresuid(who, who, who)); prctl(PR_SET_DUMPABLE, 1); }
static void in_own_namespace(struct fs* f, int how) {   /* an unprivileged user in namespaces of his own: refused (Linux allows it since 4.18), and nothing is left behind */
    (void)how; become(1000); if (unshare(CLONE_NEWUSER | CLONE_NEWNS)) { CHECK(errno == EPERM); NEED(!unshare(CLONE_NEWUSER)); }   /* (nor has he mounts of his own) */
    int fd = open("/dev/fuse", O_RDWR); CHECK(fd >= 0); char options[80]; snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    CHECK(mount("test", f->point, "fuse", MS_NOSUID | MS_NODEV, options) == -1 && errno == EPERM);
}
static void in_namespace(struct fs* f, int stay) {   /* a mount that only this mount namespace has, for a user without privileges */
    NEED(!unshare(CLONE_NEWNS)); f->uid = f->node[0].uid = 1000; start(f, ""); struct stat st; CHECK(stat(at(f, "x"), &st) == -1 && errno == EACCES);   /* not even root enters it */
    become(1000); use(f); f->ready = 1; if (stay) { CHECK(WAIT(f->command, 20000)); stop(f); }   /* else the mount goes with the namespace */
}
static void other_user(struct fs* f, int how) { (void)how; become(1000); int fd = open(at(f, "x"), O_RDONLY); CHECK(fd >= 0 && f->opener == 1000); close(fd); }
static void case_namespace(void) {
    struct fs *f = make("a"), *g = make("b"), *h = make("c"); f->apart = g->apart = h->apart = true;
    CHECK(ends(user(f, in_own_namespace, 0), 0, 20000)); CHECK(!mounted(f->point));
    pid_t p = user(g, in_namespace, 1); CHECK(WAIT(g->ready, 40000)); CHECK(!mounted(g->point)); g->command = 1; CHECK(ends(p, 0, 20000));
    CHECK(ends(user(h, in_namespace, 0), 0, 40000)); CHECK(!mounted(h->point)); drop(f); drop(g); drop(h);
    struct fs* k = make("d"); put(k, 1, "x", S_IFREG | 0600, 100, 1); start(k, ",allow_other"); int fd = open(at(k, "x"), O_RDONLY); CHECK(fd >= 0 && k->opener == 0);
    CHECK(ends(user(k, other_user, 0), 0, 20000)); close(fd); stop(k); drop(k);   /* the daemon is asked for each user */
}
static void run_program(struct fs* f, int how) { (void)how; char* arguments[] = {"program", "exit42", NULL}; execv(at(f, "program"), arguments); _exit(5); }
static void case_exec(void) {
    struct fs* f = make("a"); int fd = open("/proc/self/exe", O_RDONLY); struct stat st; NEED(fd >= 0 && !fstat(fd, &st)); struct node* n = put(f, 1, "program", S_IFREG | 0755, (uint64_t)st.st_size, 0);
    for (uint64_t done = 0; done < n->size;) { ssize_t r = read(fd, bytes(f, n) + done, n->size - done); NEED(r > 0); done += (uint64_t)r; }
    close(fd); put(f, 1, "plain", S_IFREG | 0644, 100, 1); start(f, ""); for (int i = 0; i < 2; i++) CHECK(ends(user(f, run_program, 0), 42, 30000));
    char* none[] = {"plain", NULL}; CHECK(execv(at(f, "plain"), none) == -1 && errno == EACCES); chmod(at(f, "plain"), 0755); long heap = syscall(SYS_brk, 0);   /* (it reads the file while it builds another address space) */
    CHECK(execv(at(f, "plain"), none) == -1 && errno == ENOEXEC && syscall(SYS_brk, 0) == heap); stop(f); drop(f);
}

/* ---------------- how long others wait: for a daemon that is slow, one that is silent, one that is not theirs ---------------- */
static void stranger(struct fs* f, int how) {   /* root at a user's mount: it learns nothing there, and the daemon is not asked */
    (void)how; struct stat st; struct statfs fs; CHECK(stat(at(f, "x"), &st) == -1 && errno == EACCES); CHECK(!stat(f->point, &st) && S_ISDIR(st.st_mode)); CHECK(!statfs(f->point, &fs) && fs.f_type == 0x65735546);
}
static void fill(struct fs* f, int pages) {   /* every second page; stays like `store`, so that it leaves its data to the kernel */
    uint8_t* m = map_file(at(f, "slow-pages"), (size_t)pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED); for (int i = 0; i < pages; i += 2) m[i * 4096] = 200;
    f->ready = f->ready + 1; for (;;) pause();
}
static void case_limits(void) {
    struct fs *a = make("a"), *b = make("b"); struct node *pages = put(a, 1, "slow-pages", S_IFREG | 0600, 40 * 4096, 60), *mine = put(b, 1, "mine", S_IFREG | 0600, 4096, 61); start(a, ""); start(b, "");
    uint8_t* k = map_file(at(b, "mine"), 4096, PROT_READ | PROT_WRITE, MAP_SHARED); a->delay[FUSE_WRITE] = 3000;   /* twenty requests: each is answered in time, all of them take a minute */
    pid_t w = user(a, fill, 40); CHECK(WAIT(a->ready, 20000)); pid_t p = user(b, sync_all, 0); pause_ms(500); k[100] = 201; CHECK(WAIT(bytes(b, mine)[100] == 201, 30000)); CHECK(ends(p, 0, 30000));
    int fd = open(b->point, O_RDONLY | O_DIRECTORY); k[200] = 202; int64_t begun = now(); CHECK(fd >= 0 && !syncfs(fd) && bytes(b, mine)[200] == 202); CHECK(now() - begun < 20000); close(fd);   /* only the files of its own mount */
    kill(w, SIGKILL); CHECK(ends(w, -SIGKILL, 10000)); CHECK(a->count[FUSE_WRITE] < 20); a->delay[FUSE_WRITE] = 500;
    CHECK(ends(user(a, detach, MNT_DETACH), 0, 10000)); CHECK(!mounted(a->point)); ended(a);   /* nobody waits for the end of that mount, and nothing is lost */
    for (int i = 0; i < 40; i++) CHECK(bytes(a, pages)[i * 4096] == (i & 1 ? pattern(60, (uint64_t)i * 4096) : 200));
    drop(a); munmap(k, 4096); stop(b); drop(b);

    struct fs *c = make("c"), *d = make("d"); c->valid = 0; put(c, 1, "two", S_IFREG | 0600, 4096, 62); start(c, "");
    w = user(c, store, 0); CHECK(WAIT(c->ready, 20000)); hang_all(c, true); kill(w, SIGKILL); CHECK(ends(w, -SIGKILL, 10000));
    CHECK(ends(user(c, detach, MNT_DETACH), 0, 10000)); CHECK(!mounted(c->point));   /* silent, and what it said about its root directory is too old: the way to a mount point does not lead through its daemon */
    start(d, ""); quick(d, 0); stop(d); for (unsigned i = 0; i < DAEMONS; i++) pthread_join(c->threads[i], NULL); close(c->dev); drop(c); drop(d);
    d = make("d"); d->uid = d->node[0].uid = 1000; d->valid = 0; put(d, 1, "x", S_IFREG | 0600, 100, 63); start(d, ""); CHECK(WAIT(d->count[FUSE_INIT], 10000)); hang_all(d, true);
    CHECK(ends(user(d, stranger, 0), 0, 10000)); CHECK(!d->held); stop(d); drop(d);
}

/* ---------------- all cases, side by side after the first ones; the last one alone, for its times ---------------- */
static const struct { const char* name; void (*run)(void); int seconds, group; } cases[] = {
    {"files", case_files, 60, 0}, {"background", case_background, 60, 0}, {"signals", case_signals, 60, 1}, {"errors", case_errors, 60, 1}, {"cut", case_cut, 60, 1}, {"buffers", case_buffers, 60, 1},
    {"detach", case_detach, 90, 1}, {"dead", case_dead, 60, 1}, {"small", case_small, 90, 1}, {"changes", case_changes, 60, 1}, {"unlinked", case_unlinked, 60, 1}, {"namespace", case_namespace, 90, 1}, {"exec", case_exec, 60, 1}, {"hanging", case_hanging, 150, 1}, {"limits", case_limits, 120, 2},
};
#define CASES (sizeof(cases) / sizeof(cases[0]))
static void calls(void) {   /* where every thread is */
    DIR* d = opendir("/proc"); if (!d) return;
    for (struct dirent* e; (e = readdir(d));) if (e->d_name[0] >= '0' && e->d_name[0] <= '9') {
        char path[300]; snprintf(path, sizeof(path), "/proc/%s/task", e->d_name); DIR* t = opendir(path); if (!t) continue;
        for (struct dirent* k; (k = readdir(t));) if (k->d_name[0] != '.') { char file[600], line[200] = ""; snprintf(file, sizeof(file), "%s/%s/syscall", path, k->d_name); int fd = open(file, O_RDONLY); if (fd >= 0) { if (read(fd, line, sizeof(line) - 1) < 0) line[0] = 0; close(fd); } dprintf(1, "[64] FUSE NOTE thread %s: %s%s", k->d_name, line, strchr(line, '\n') ? "" : "\n"); }
        closedir(t);
    }
    closedir(d);
}
static int count_processes(void) { int count = 0; DIR* d = opendir("/proc"); if (!d) return -1; for (struct dirent* e; (e = readdir(d));) if (e->d_name[0] >= '0' && e->d_name[0] <= '9') count++; closedir(d); return count; }
static size_t mount_list(char* text, size_t room) { int fd = open("/proc/self/mounts", O_RDONLY); size_t used = 0; ssize_t n; while (fd >= 0 && used < room - 1 && (n = read(fd, text + used, room - 1 - used)) > 0) used += (size_t)n; text[used] = 0; if (fd >= 0) close(fd); return used; }
static void clean(const char* name) {   /* after a case that failed: nothing of it may hold up the others */
    for (const char* tag = "abcd"; *tag; tag++) { char point[80]; snprintf(point, sizeof(point), "/tmp/fuse-%s-%c", name, *tag); umount2(point, MNT_FORCE); rmdir(point); }
}
int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "exit42")) return 42;
    char only[64] = ""; int fd = open("/nexus/fuse-only", O_RDONLY); if (fd >= 0) { ssize_t n = read(fd, only, sizeof(only) - 1); only[n > 0 ? n : 0] = 0; only[strcspn(only, "\r\n")] = 0; close(fd); }
    if (!only[0] || !strcmp(only, "first")) {
        testing = "first"; dprintf(1, "[64] FUSE RUN: first\n"); CHECK(getpid() == 1); first_process();
        if (failures) return 1;
        dprintf(1, "[64] FUSE PASS: first\n");
        testing = "main";
    }
    umask(022); static char before[32768], after[32768]; mount_list(before, sizeof(before)); int processes = count_processes(), bad = 0; prctl(PR_SET_CHILD_SUBREAPER, 1); signal(SIGPIPE, SIG_IGN);
    for (int group = 0; group < 3; group++) {
        pid_t running[CASES] = {0}; int64_t begun[CASES], left = 0;
        for (unsigned i = 0; i < CASES; i++) if (cases[i].group == group && (!only[0] || !strcmp(only, cases[i].name))) {
            dprintf(1, "[64] FUSE RUN: %s\n", cases[i].name); begun[i] = now(); running[i] = fork(); NEED(running[i] >= 0); left++;
            if (!running[i]) { setpgid(0, 0); testing = cases[i].name; cases[i].run(); _exit(failures != 0); }
        }
        while (left) {
            int status; pid_t p;
            while ((p = waitpid(-1, &status, WNOHANG)) > 0) for (unsigned i = 0; i < CASES; i++) if (running[i] == p) {
                running[i] = 0; left--; int ms = (int)(now() - begun[i]);
                if (WIFEXITED(status) && !WEXITSTATUS(status)) dprintf(1, "[64] FUSE PASS: %s (%d ms)\n", cases[i].name, ms);
                else { dprintf(1, "[64] FUSE FAIL: %s, status 0x%x after %d ms\n", cases[i].name, status, ms); bad++; kill(-p, SIGKILL); clean(cases[i].name); }
            }
            for (unsigned i = 0; i < CASES; i++) if (running[i] && now() - begun[i] > cases[i].seconds * 1000LL) {
                dprintf(1, "[64] FUSE FAIL: %s hangs (%d s)\n", cases[i].name, cases[i].seconds); calls(); bad++; kill(-running[i], SIGKILL);
                p = running[i]; if (!WAIT(waitpid(p, &status, WNOHANG) == p, 10000)) { dprintf(1, "[64] FUSE FAIL: %s cannot be killed\n", cases[i].name); calls(); }
                running[i] = 0; left--; clean(cases[i].name);
            }
            pause_ms(10);
        }
    }
    bool alone = WAIT((waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD), 10000); mount_list(after, sizeof(after));
    if (!alone || count_processes() != processes) { dprintf(1, "[64] FUSE FAIL: processes are left (%d, %d before)\n", count_processes(), processes); calls(); bad++; }
    if (strcmp(before, after)) { dprintf(1, "[64] FUSE FAIL: the mounts are not the ones of before\n%s", after); bad++; }
    if (bad) { dprintf(1, "[64] FUSE FAIL: %d failures\n", bad); return 1; }
    dprintf(1, "[64] FUSE ALL PASSED\n"); return 0;
}
