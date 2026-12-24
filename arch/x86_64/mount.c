/* Mounted filesystems beside the root: see mount.h.
 *
 * Routing: vfs.h redirects the kernel's fat32_ and disk_ calls (outside vfs.c and this file) to the mnt_* functions
 * below. A path is matched against the attached mount points (longest prefix, the latest mount on a point wins);
 * a handle carries its mount id. The root filesystem keeps its own code (vfs.c: FAT32 or ext4) untouched.
 *
 * Policy: mount(2) needs CAP_SYS_ADMIN, except two desktop cases a udisks/fusermount setup would allow the
 * active session user: a hot-plugged USB block device mounted nosuid,nodev at /media/<user>/<name> (the
 * directory is created by the kernel when missing, as udisks does, and removed at unmount), and FUSE mounts
 * with nosuid,nodev, user_id = the caller, on a directory the caller may write. Such mounts record their owner,
 * who may unmount them. umount2 honours MNT_DETACH (lazy: unreachable at once, released when no file, cwd or
 * mapping uses it), MNT_FORCE (FUSE: the connection is aborted) and EBUSY otherwise. MS_REMOUNT switches
 * ro/rw and the per-mount flags, MS_BIND makes a directory visible elsewhere, MS_MOVE moves a mount,
 * propagation flags are accepted (one namespace, no propagation). */
#define MOUNT_IMPLEMENTATION
#include "mount.h"
#include "../../kernel/vga.h"
#include "storage_util.h"
#include "cgroup.h"

int kernel_user_path(uint64_t address, char* path);
int kernel_path_at(uint64_t directory, char* path, bool follow, struct open_file** bound);
struct open_file* kernel_file(uint64_t fd);
fat32_file_t* kernel_file_disk(struct open_file* file);
struct memory_file* kernel_file_memory(struct open_file* file);
int kernel_resolved_stat(const char* path, struct open_file* bound, bool follow, struct linux_stat* st);
unsigned filesystem_umask(void);
bool credentials_in_group(struct credentials* credentials, uint32_t gid, bool real);
bool credentials_access_capable(struct credentials* credentials, unsigned capability);
bool credentials_kernel_from_visible(uint32_t id, bool group, uint32_t* result);
void credentials_exec_setid(bool set_uid, uint32_t uid, bool set_gid, uint32_t gid);
bool kernel_mount_busy(unsigned id);
void memory_file_forget_mount(unsigned id);
struct block_partition* storage_partition(unsigned device);
bool boot_option(const char* word);
int fsprobe_resolve(const char* spec, char* device, unsigned capacity);   /* fsprobe.c: UUID=/LABEL=/PARTUUID= */
int fsprobe_type(struct block_partition* part, char* type, unsigned capacity);

#define CAP_CHOWN 0
#define CAP_DAC_OVERRIDE 1
#define CAP_DAC_READ_SEARCH 2
#define CAP_FOWNER 3
#define CAP_FSETID 4
#define CAP_MKNOD 27
#define CAP_SYS_ADMIN 21
#define S_IFMT 0170000
#define S_IFLNK 0120000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFBLK 0060000
#define S_IFCHR 0020000
#define S_IFIFO 0010000
#define S_IFSOCK 0140000
#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#define DESKTOP_UID 1000
#define DESKTOP_USER "nexus"
#define MAX_MOUNTS 128
static void root_source(char* out);
const char* mount_virtual_path(const char* path, char* buffer);
struct mnt_namespace;
static int unmount_from(struct mnt_namespace* ns, struct mount* m, bool force);
static void sb_teardown(struct mount* sb, bool force);

/* Mount namespaces (CLONE_NEWNS): each holds its own list of mount entries; `mounts` below is always the list of the
 * running task's namespace (filesystem_state.mntns, kernel.c). A filesystem instance (superblock) is the entry that
 * mounted it (ops != NULL, bound == NULL); copies in other namespaces and bind mounts refer to it through `bound` and
 * keep it alive (sb_users): it is torn down when its last entry goes, wherever that is. Superblocks whose own entry
 * was unmounted while others still use it stay on `orphans`. */
struct mnt_namespace {
    unsigned references; uint64_t inode;
    struct user_namespace* owner;          /* CAP_SYS_ADMIN over the namespace is checked against it */
    struct mount* head; unsigned total;
    unsigned virtual_count;                /* virtual mounts (proc, sysfs, cgroup2, devpts, binds of /dev nodes) */
    uint8_t root_propagation;              /* of the namespace root ("/"): MS_SHARED etc. as given */
    char pivoted_from[FAT32_PATH_MAX];     /* the last pivot_root's old root (an open "/" from before still names it) */
    unsigned pivoted_id;                   /* ...and the entry that shows it now, at put_old (0: none) */
    struct mnt_namespace* next_ns;
    uint64_t event;                        /* abi3b: Linux ns->event - bumped by every change of the table (touch_namespace) */
};
static struct mnt_namespace init_mntns = {.references = 1, .inode = 0xF0000000U - 8U, .root_propagation = 1};   /* "/" shared, as under systemd */
static struct mnt_namespace* all_namespaces = &init_mntns;
static struct mount* orphans;            /* superblocks without an entry of their own, still bound elsewhere */
static uint64_t next_mntns_inode = 0xF0200000ULL;
struct mnt_namespace* filesystem_mntns(struct filesystem_state* state);   /* kernel.c */
static struct mnt_namespace* mntns_now(void) { struct mnt_namespace* ns = filesystem_mntns(NULL); return ns ? ns : &init_mntns; }
#define mounts (mntns_now()->head)
#define mount_total (mntns_now()->total)
#define FOR_ALL_MOUNTS(m) for (struct mnt_namespace* ns_ = all_namespaces; ns_; ns_ = ns_->next_ns) for (struct mount* m = ns_->head; m; m = m->next)
static unsigned next_id = 2, anonymous_minor = 40;
unsigned mount_count(void) { return mount_total; }
uint32_t mount_current_uid(void) { return credentials_kernel_id(credentials_current(), false, 3); }
uint32_t mount_current_gid(void) { return credentials_kernel_id(credentials_current(), true, 3); }
/* A driver's inode number: ino, with generation as its upper 32 bits (FUSE node ids, large FAT slots). */
uint64_t mount_identity(const fat32_file_t* f) { uint64_t id = (uint64_t)f->generation << 32 | f->ino; return id ? id : 1; }
static bool capable(unsigned capability) { return credentials_capable(credentials_current(), NULL, capability); }
/* cont3 userns inode caps (credentials.c): a capability over a file counts in the caller's user namespace when the
 * file's owner and group are mapped there (Linux capable_wrt_inode_uidgid) */
bool credentials_capable_wrt(uint32_t uid, uint32_t gid, unsigned capability);
bool credentials_access_capable_wrt(struct credentials* c, uint32_t uid, uint32_t gid, unsigned capability);
#define capable_on(f, cap) credentials_capable_wrt((f)->uid, (f)->gid, (cap))

/* ---- table ---- */
static bool prefix_of(const struct mount* m, const char* path) {
    if (m->path_length == 1) return path[0] == '/';
    return !strncmp(path, m->path, m->path_length) && (!path[m->path_length] || path[m->path_length] == '/');
}
struct mount* mount_find(const char* path, const char** rest) {
    if (!mounts || !path || path[0] != '/') return NULL;
    struct mount* best = NULL;
    for (struct mount* m = mounts; m; m = m->next)
        if (!m->detached && prefix_of(m, path) && (!best || m->path_length >= best->path_length)) best = m;
    if (best && rest) { const char* r = path + best->path_length; while (*r == '/') r++; *rest = r; }
    return best;
}
struct mount* mount_by_id(unsigned id) {   /* handles carry superblock ids, which may live in any namespace */
    for (struct mount* m = mounts; m; m = m->next) if (m->id == id) return m;
    FOR_ALL_MOUNTS(m) if (m->id == id) return m;
    for (struct mount* m = orphans; m; m = m->next) if (m->id == id) return m;
    return NULL;
}
struct mount* mount_superblock(struct mount* m) { return m && m->bound ? m->bound : m; }
/* A mount whose device is a suspended dm device (dmsetup suspend, cryptsetup luksSuspend) is frozen: new operations
 * wait here, before any driver state is touched, until the device resumes -- the freeze Linux does before a dm
 * suspend. Operations cannot be half done at the suspend: the suspend ioctl runs under the big lock past the I/O
 * barrier. Contexts that cannot sleep go on (dm_rw then fails their I/O and write-back keeps its dirty data). */
static int thaw_channel;
static bool filesystem_of_frozen(const struct mount* m) { return m->frozen || (m->bound && m->bound->frozen); }
void kernel_io_sleep(void* channel, uint64_t deadline);
unsigned spin_held_count(void);
static bool may_wait(void) { return cpu_self()->task && kernel_lock_held() && spin_held_count() == (cpu_self()->vm_held ? 1u : 0u); }
static struct mount* thawed_by_id(unsigned id) {   /* mount_by_id after any freeze; looked up again after sleeping */
    struct mount* m = mount_by_id(id);
    while (m && filesystem_of_frozen(m) && may_wait()) { kernel_io_sleep(&thaw_channel, native_clock_ns() + 20000000ULL); m = mount_by_id(id); }
    return m;
}
void mount_freeze_device(struct block_device* dev, bool freeze) {
    FOR_ALL_MOUNTS(m) if (m->part && m->part->dev == dev) m->frozen = freeze;
    for (struct mount* m = orphans; m; m = m->next) if (m->part && m->part->dev == dev) m->frozen = freeze;
    if (!freeze) task_wake_channel(&thaw_channel);
}
static struct mount* filesystem_of(struct mount* m) { return m && m->bound ? m->bound : m; }   /* bind mounts share the source's driver */
bool mount_path(const char* path) { struct mount* m = mount_find(path, NULL); return m && !m->virtual_mount && (m->ops || m->bound); }
static bool readonly(const struct mount* m) {
    return (m->flags & MS_RDONLY) || m->dead || (m->part && m->part->dev->read_only) || (m->bound && readonly(m->bound));
}
bool disk_file_readonly(const fat32_file_t* file) {
    if (!file->mount) return disk_is_readonly();
    struct mount* m = mount_by_id(file->mount);
    return !m || readonly(m);
}
uint64_t disk_file_max_size(const fat32_file_t* file) {
    if (!file->mount) return disk_max_file_size();
    struct mount* m = filesystem_of(mount_by_id(file->mount));
    return m && m->ops && m->ops->max_file_size ? m->ops->max_file_size : 0xFFFFFFFFULL;
}

/* ---- path translation for bind mounts ----
 * A mount resolves a path to (filesystem mount or NULL for the root fs, path below that filesystem's root). */
/* abi3b: rest/full are PATH_MAX buffers that translate() allocates once it found a mount; TARGET(t) frees them at scope
 * exit. After a false translate() they may be NULL. */
struct target { struct mount* m; struct mount* fs; bool virtual_path; char* rest; char* full; };
static void target_done(struct target* t) { kpath_free(t->rest); kpath_free(t->full); }
#define TARGET(name) struct target name __attribute__((cleanup(target_done))) = {0}
static bool translate(const char* path, struct target* t) {
    const char* rest = NULL; t->m = mount_find(path, &rest); t->fs = NULL; t->virtual_path = false;
    if (t->rest) t->rest[0] = 0;
    while (t->m && filesystem_of_frozen(t->m) && may_wait()) {   /* a suspended dm device below: wait, then resolve again */
        kernel_io_sleep(&thaw_channel, native_clock_ns() + 20000000ULL); t->m = mount_find(path, &rest);
    }
    if (!t->m) return false;
    if (!t->rest) t->rest = kpath_alloc();
    if (!t->full) t->full = kpath_alloc();
    t->rest[0] = t->full[0] = 0;
    const char* tail = rest;   /* (inside the caller's path, never one of t's buffers) */
    struct mount* m = t->m;
    if (m->virtual_mount) { t->virtual_path = true; strcpy(t->full, "/"); return true; }   /* proc/sys/dev views: no driver here */
    if (m->bound || !m->ops) {   /* bind: prefix the source directory */
        if (strlen(m->subdir) + 1 + strlen(tail) >= FAT32_PATH_MAX) return false;
        strcpy(t->rest, m->subdir);
        if (tail[0]) { if (t->rest[0]) strcat(t->rest, "/"); strcat(t->rest, tail); }
        t->fs = m->bound;
        if (!t->fs) { strcpy(t->full, "/"); strcat(t->full, t->rest); }   /* a root-filesystem directory */
        return true;
    }
    t->fs = m; strcpy(t->rest, tail);
    return true;
}
/* After a driver produced a handle: identity, mount id, root naming. */
static uint8_t kind_of(uint32_t mode) {   /* the kernel's native kinds (ext4 mode_kind): symlinks, sockets, fifos, devices */
    switch (mode & 0170000) { case 0140000: return 1; case 0120000: return 2; case 0010000: return 3; case 0020000: return 4; case 0060000: return 5; default: return 0; }
}
static void stamp(struct mount* view, struct mount* fs, fat32_file_t* f, bool root) {
    f->mount = fs->id; f->native_kind = kind_of(f->mode);
    if (!f->dir_lba) f->dir_lba = MOUNT_ROOT_LBA;
    f->native_ino = MOUNT_INO(fs, mount_identity(f));
    if (root && view) { strncpy(f->name, view->root_name, FAT32_LFN_MAX); f->name[FAT32_LFN_MAX] = 0; }
}
static int fs_lookup(struct mount* view, struct mount* fs, const char* rest, fat32_file_t* out) {
    if (fs->dead) return fs->ops && (fs->ops->flags & MOUNT_FUSE) ? -107 : -5;   /* a dead FUSE daemon: ENOTCONN */
    memset(out, 0, sizeof(*out));
    int error = fs->ops->lookup(fs, rest, out);
    if (error) return error;
    stamp(view, fs, out, !rest[0] || (view && view->bound && !strcmp(rest, view->subdir)));
    return 0;
}

/* ---- fat32_* / disk_* routing ---- */
bool mnt_lookup(const char* path, fat32_file_t* out) {
    TARGET(t);
    if (!translate(path, &t)) { bool found = disk_lookup(path, out); if (found) out->mount = 0; return found; }
    if (t.virtual_path) return false;   /* proc.c / device.c serve it */
    if (!t.fs) {
        bool found = disk_lookup(t.full, out); if (!found) return false;
        out->mount = 0;
        if (!t.rest[0] || !strcmp(t.rest, t.m->subdir)) { strncpy(out->name, t.m->root_name, FAT32_LFN_MAX); out->name[FAT32_LFN_MAX] = 0; }
        return true;
    }
    return fs_lookup(t.m, t.fs, t.rest, out) == 0;
}
int mnt_lookup_status(const char* path, fat32_file_t* out) {
    TARGET(t);
    if (!translate(path, &t)) { int r = disk_lookup_status(path, out); if (!r) out->mount = 0; return r; }
    if (t.virtual_path) return -2;
    if (!t.fs) { int r = disk_lookup_status(t.full, out); if (!r) { out->mount = 0; if (!t.rest[0]) strcpy(out->name, t.m->root_name); } return r; }
    int error = fs_lookup(t.m, t.fs, t.rest, out);
    return !error ? 0 : error == -2 || error == -20 || error == -36 ? -2 : error == -107 ? -107 : -5;
}
int mnt_refresh_file(fat32_file_t* file) {
    if (!file->mount) return disk_refresh_file(file);
    struct mount* m = thawed_by_id(file->mount);
    if (!m || m->dead) return -1;
    if (file->detached || !m->ops->refresh) return 0;
    char name[FAT32_LFN_MAX + 1]; strcpy(name, file->name);
    int error = m->ops->refresh(m, file);
    if (!error) { file->mount = m->id; file->native_kind = kind_of(file->mode); file->native_ino = MOUNT_INO(m, mount_identity(file)); if (file->dir_lba == MOUNT_ROOT_LBA) strcpy(file->name, name); }
    return error ? -1 : 0;
}
int32_t mnt_read_file(fat32_file_t* file, uint64_t offset, uint64_t length, void* buffer) {
    if (!file->mount) return disk_read_file(file, offset, length, buffer);
    struct mount* m = thawed_by_id(file->mount);
    if (!m || m->dead) return -1;
    if (length > 0x7FFFFFFFULL) length = 0x7FFFFFFFULL;
    int64_t r = m->ops->read(m, file, offset, length, buffer);
    file->mount = m->id;
    return r < 0 ? -1 : (int32_t)r;
}
static struct { unsigned mount; uint64_t ino, next_index, cookie, used; } dir_cursors[16];
static uint64_t dir_clock;
int mnt_read_dir_at(const fat32_file_t* dir, uint64_t* cookie, fat32_file_t* out) {
    if (!dir->mount) { int r = disk_read_dir_at(dir, cookie, out); if (r > 0) out->mount = 0; return r; }
    struct mount* m = thawed_by_id(dir->mount);
    if (!m || m->dead) return -1;
    memset(out, 0, sizeof(*out));
    int r = m->ops->readdir(m, dir, cookie, out);
    if (r > 0) stamp(NULL, m, out, false);
    return r < 0 ? -1 : r;
}
int mnt_read_dir_entry(const fat32_file_t* dir, uint32_t index, fat32_file_t* out) {
    if (!dir->mount) { int r = disk_read_dir_entry(dir, index, out); if (r > 0) out->mount = 0; return r; }
    unsigned pick = 0; bool found = false;
    for (unsigned i = 0; i < 16; i++)
        if (dir_cursors[i].mount == dir->mount && dir_cursors[i].ino == dir->ino && dir_cursors[i].next_index <= index &&
            (!found || dir_cursors[i].next_index > dir_cursors[pick].next_index)) { pick = i; found = true; }
    if (!found) {
        for (unsigned i = 1; i < 16; i++) if (dir_cursors[i].used < dir_cursors[pick].used) pick = i;
        dir_cursors[pick].mount = dir->mount; dir_cursors[pick].ino = dir->ino; dir_cursors[pick].next_index = 0; dir_cursors[pick].cookie = 0;
    }
    dir_cursors[pick].used = ++dir_clock;
    fat32_file_t skip;
    while (dir_cursors[pick].next_index < index) {
        int r = mnt_read_dir_at(dir, &dir_cursors[pick].cookie, &skip);
        if (r <= 0) { dir_cursors[pick].mount = 0; return r; }
        dir_cursors[pick].next_index++;
    }
    int r = mnt_read_dir_at(dir, &dir_cursors[pick].cookie, out);
    if (r == 1) dir_cursors[pick].next_index++; else dir_cursors[pick].mount = 0;
    return r;
}
static int create_in(const char* path, uint32_t mode, uint32_t rdev, const char* link_target, fat32_file_t* out, bool posix_ids) {
    TARGET(t);
    if (!translate(path, &t)) return 1;   /* not mine */
    if (t.virtual_path) return -2;        /* nothing is created in proc/sys/dev views */
    if (!t.fs) return 2;                  /* bind of a root directory: the caller uses the root with t.full */
    if (readonly(t.fs) || readonly(t.m)) return -30;
    if (!t.rest[0]) return -17;
    uint32_t uid = mount_current_uid(), gid = mount_current_gid();
    if (posix_ids && (mode & S_IFMT) != S_IFLNK) mode = (mode & S_IFMT) | (mode & 07777 & ~filesystem_umask());
    /* setgid directories pass their group on (POSIX filesystems) */
    if (t.fs->ops->flags & MOUNT_POSIX) {
        KPATH(parent); strcpy(parent, t.rest); char* slash = s_strrchr(parent, '/');
        if (slash) *slash = 0; else parent[0] = 0;
        fat32_file_t dir;
        if (!fs_lookup(NULL, t.fs, parent, &dir) && (dir.mode & S_ISGID)) { gid = dir.gid; if ((mode & S_IFMT) == S_IFDIR) mode |= S_ISGID; }
        if (posix_ids && (mode & S_IFMT) != S_IFDIR && (mode & S_ISGID) && !credentials_in_group(credentials_current(), gid, false) && !capable(CAP_FSETID))
            mode &= ~S_ISGID;   /* abi3b: a non-member's file in a set-group-ID directory loses S_ISGID (Linux mode_strip_sgid; LTP creat09) */
    }
    if (t.fs->dead) return -5;
    memset(out, 0, sizeof(*out));
    int error = t.fs->ops->create(t.fs, t.rest, mode, uid, gid, rdev, link_target, out);
    if (!error) stamp(t.m, t.fs, out, false);
    return error;
}
static void root_target(const char* path, char* full) { TARGET(t); if (translate(path, &t) && !t.fs && !t.virtual_path) strcpy(full, t.full); else strcpy(full, path); }
static int fat_create_code(int error) { return !error ? 0 : error == -17 ? -2 : error == -2 || error == -20 ? -3 : error == -28 ? -4 : -1; }
int mnt_create_path(const char* path, bool is_dir, fat32_file_t* out) {
    int r = create_in(path, is_dir ? S_IFDIR | 0777 : S_IFREG | 0666, 0, NULL, out, true);
    if (r == 1 || r == 2) { KPATH(full); root_target(path, full); int e = disk_create_path(full, is_dir, out); if (!e) out->mount = 0; return e; }
    return fat_create_code(r);
}
int mnt_create_socket_path(const char* path, fat32_file_t* out) {
    int r = create_in(path, S_IFSOCK | 0777, 0, NULL, out, true);
    if (r == 1 || r == 2) { KPATH(full); root_target(path, full); int e = disk_create_socket_path(full, out); if (!e) out->mount = 0; return e; }
    return fat_create_code(r);
}
int mnt_create_node(const char* path, uint32_t mode, uint32_t rdev, const char* target, fat32_file_t* out) {
    TARGET(t);
    if (translate(path, &t) && t.fs && (t.m->flags & MS_NODEV) && ((mode & S_IFMT) == S_IFCHR || (mode & S_IFMT) == S_IFBLK)) {
        /* nodev: nodes may be created (Linux allows mknod), they just cannot be opened as devices */
    }
    int r = create_in(path, mode, rdev, target, out, true);
    if (r == 1 || r == 2) { KPATH(full); root_target(path, full); int e = disk_create_node(full, mode, rdev, target, out); if (!e) out->mount = 0; return e; }
    return r;
}
int mnt_write_file(fat32_file_t* file, uint64_t offset, uint64_t length, const void* buffer) {
    if (!file->mount) return disk_write_file(file, offset, length, buffer);
    struct mount* m = thawed_by_id(file->mount);
    if (!m || m->dead) return -1;
    if (readonly(m)) return -1;
    if (length > 0x7FFFFFFFULL) return -1;
    int64_t r = m->ops->write(m, file, offset, length, buffer);
    file->mount = m->id;
    return r == -28 ? -2 : r < 0 ? -1 : (int)r;
}
int mnt_truncate_file(fat32_file_t* file, uint64_t size) {
    if (!file->mount) return disk_truncate_file(file, size);
    struct mount* m = thawed_by_id(file->mount);
    if (!m || m->dead || readonly(m)) return -1;
    int r = m->ops->truncate(m, file, size);
    file->mount = m->id;
    return r == -28 ? -2 : r ? -1 : 0;
}
static int unlink_in(const char* path, int directory, fat32_file_t* victim) {
    TARGET(t);
    if (!translate(path, &t)) return 1;
    if (t.virtual_path) return -1;
    if (!t.fs) return 2;
    if (!t.rest[0] || (t.m->bound && !strcmp(t.rest, t.m->subdir))) return -16;   /* the mount root itself */
    if (readonly(t.fs) || readonly(t.m)) return -30;
    if (t.fs->dead) return -5;
    memset(victim, 0, sizeof(*victim));
    int error = t.fs->ops->unlink(t.fs, t.rest, directory, victim);
    if (!error) stamp(NULL, t.fs, victim, false);
    return error;
}
int mnt_remove_path(const char* path) {
    fat32_file_t victim;
    int r = unlink_in(path, -1, &victim);
    if (r == 1 || r == 2) { KPATH(full); root_target(path, full); return disk_remove_path(full); }
    if (r) return r == -2 ? -1 : r == -39 ? -3 : r == -16 ? -2 : -1;
    if (victim.detached) { struct mount* m = mount_by_id(victim.mount); if (m && m->ops->release) m->ops->release(m, &victim); }
    return 0;
}
int mnt_detach_path(const char* path, fat32_file_t* detached) {
    int r = unlink_in(path, -1, detached);
    if (r == 1 || r == 2) { KPATH(full); root_target(path, full); int e = disk_detach_path(full, detached); if (!e) detached->mount = 0; return e; }
    return r;
}
int mnt_dispose_file(fat32_file_t* file) {
    if (!file->mount) return disk_dispose_file(file);
    struct mount* m = thawed_by_id(file->mount);
    if (!m) return 0;                 /* the filesystem is gone: nothing left to free */
    if (m->dead || !m->ops->release) return 0;
    return m->ops->release(m, file) < 0 ? -1 : 0;
}
int mnt_rename_path(const char* from, const char* to, bool no_replace, fat32_file_t* moved, fat32_file_t* replaced) {
    TARGET(a); TARGET(b); bool am = translate(from, &a), bm = translate(to, &b);
    if (!am && !bm) { int e = disk_rename_path(from, to, no_replace, moved, replaced); if (!e) { moved->mount = 0; replaced->mount = 0; } return e; }
    if ((am && a.virtual_path) || (bm && b.virtual_path)) return -18;
    struct mount* fa = am ? a.fs : NULL; struct mount* fb = bm ? b.fs : NULL;
    if (fa != fb || (am && !bm) || (!am && bm)) {
        if (am && bm && !fa && !fb) {   /* both inside root-directory binds */
            int e = disk_rename_path(a.full, b.full, no_replace, moved, replaced);
            if (!e) { moved->mount = 0; replaced->mount = 0; }
            return e;
        }
        return -18;                   /* EXDEV across filesystems */
    }
    if (!fa) {
        int e = disk_rename_path(a.full, b.full, no_replace, moved, replaced);
        if (!e) { moved->mount = 0; replaced->mount = 0; }
        return e;
    }
    if (!a.rest[0] || !b.rest[0]) return -16;
    if (readonly(fa) || readonly(a.m) || readonly(b.m)) return -30;
    if (fa->dead) return -5;
    memset(moved, 0, sizeof(*moved)); memset(replaced, 0, sizeof(*replaced));
    int e = fa->ops->rename(fa, a.rest, b.rest, no_replace ? 1u : 0u, moved, replaced);
    if (!e) { stamp(NULL, fa, moved, false); if (replaced->ino || replaced->detached) stamp(NULL, fa, replaced, false); else replaced->native_ino = 0; }
    return e;
}
int mnt_begin_download(const char* path, fat32_file_t* out) {
    if (mount_path(path)) return -1;    /* staged downloads target the root filesystem */
    int e = disk_begin_download(path, out); if (!e) out->mount = 0; return e;
}
int mnt_finish_download(fat32_file_t* file) { return file->mount ? -1 : disk_finish_download(file); }
int mnt_finish_symlink(fat32_file_t* file) { return file->mount ? -1 : disk_finish_symlink(file); }
int mnt_abort_download(fat32_file_t* file) { return file->mount ? -1 : disk_abort_download(file); }
static int setattr_file(fat32_file_t* file, const struct mount_attr* attr) {
    struct mount* m = thawed_by_id(file->mount);
    if (!m || m->dead) return -5;
    if (readonly(m)) return -30;
    if (!m->ops->setattr) return -1;
    int e = m->ops->setattr(m, file, attr);
    file->mount = m->id;   /* drivers rebuild handles (refresh): the mount id is the mount layer's */
    if (!e) file->native_ino = MOUNT_INO(m, mount_identity(file));
    return e;
}
static int64_t fat_time_ns(uint16_t date, uint16_t time) { return (int64_t)fat32_time_to_unix(date, time) * 1000000000LL; }
/* abi3b: FS_IOC_GETFLAGS / SETFLAGS of a tmpfs file (Linux shmem_fileattr_set: IMMUTABLE APPEND NODUMP NOATIME); other
 * mounted filesystems: ENOTTY. Owner or CAP_FOWNER; IMMUTABLE/APPEND changes need CAP_LINUX_IMMUTABLE. */
int mnt_inode_flags(fat32_file_t* file, bool set, uint32_t* flags) {
    struct mount* m = mount_superblock(mount_by_id(file->mount));
    if (!m || !m->ops || !m->ops->name || strcmp(m->ops->name, "tmpfs")) return -25;
    mnt_refresh_file(file);
    if (!set) { *flags = file->iflags & 0xF0U; return 0; }
    if (*flags & ~0xF0U & ~0x80000U) return -95;   /* (flags tmpfs does not keep) */
    if (mount_current_uid() != file->uid && !capable(3 /* CAP_FOWNER */)) return -1;
    if (((*flags ^ file->iflags) & 0x30U) && !capable(9 /* CAP_LINUX_IMMUTABLE */)) return -1;
    struct mount_attr a; memset(&a, 0, sizeof(a)); a.valid = EXT4_ATTR_FLAGS; a.iflags = *flags & 0xF0U;
    return setattr_file(file, &a);
}
int mnt_set_times(fat32_file_t* file, uint16_t date, uint16_t time) {
    if (!file->mount) return disk_set_times(file, date, time);
    struct mount_attr attr = {.valid = EXT4_ATTR_MTIME | EXT4_ATTR_CTIME, .mtime = fat_time_ns(date, time), .ctime = (int64_t)native_realtime_ns()};
    return setattr_file(file, &attr) ? -1 : 0;
}
int64_t mnt_mtime_ns(const fat32_file_t* file) { return file->mount ? file->mtime : disk_mtime_ns(file); }
int mnt_file_stamp(fat32_file_t* file, uint64_t changed_ns) {
    if (!file->mount) return disk_file_stamp(file, changed_ns);
    if (file->detached) return 0;
    struct mount_attr attr = {.valid = EXT4_ATTR_MTIME | EXT4_ATTR_CTIME, .mtime = (int64_t)changed_ns,
                              .ctime = file->ctime > (int64_t)changed_ns ? file->ctime : (int64_t)changed_ns};
    return setattr_file(file, &attr) ? -5 : 0;
}
void mnt_write_privs(fat32_file_t* file) {
    if (!file->mount) { disk_write_privs(file); return; }
    struct mount* m = mount_by_id(file->mount);
    if (!m || !(m->ops->flags & MOUNT_POSIX) || !(file->mode & (S_ISUID | S_ISGID)) || (file->mode & S_IFMT) != S_IFREG || capable_on(file, CAP_FSETID)) return;
    unsigned mode = file->mode & ~S_ISUID;
    if ((file->mode & S_ISGID) && (file->mode & 010)) mode &= ~S_ISGID;
    if (mode == file->mode) return;
    struct mount_attr attr = {.valid = EXT4_ATTR_MODE, .mode = mode & 07777};
    if (!setattr_file(file, &attr)) file_refresh_views(file);
}

/* ---- permissions ---- */
static int mode_check(const struct mount* m, const fat32_file_t* f, unsigned mask, bool real_ids) {
    struct credentials* c = credentials_current();
    uint32_t uid = credentials_kernel_id(c, false, real_ids ? 0 : 3);
    if ((m->ops->flags & MOUNT_FUSE) && !(m->fsflags & MOUNT_F_ALLOW_OTHER) && m->owner != ~0U && uid != m->owner) return -13;   /* fuse: user_id only, root included (Linux) */
    if ((m->ops->flags & MOUNT_FUSE) && !(m->fsflags & MOUNT_F_DEFAULT_PERMISSIONS)) return 0;   /* the daemon decides */
    unsigned mode = f->mode, perm;
    if (uid == f->uid) perm = (mode >> 6) & 7;
    else if (credentials_in_group(c, f->gid, real_ids)) perm = (mode >> 3) & 7;
    else perm = mode & 7;
    if ((perm & mask) == mask) return 0;
    bool dir = (mode & S_IFMT) == S_IFDIR;
    bool override = real_ids ? credentials_access_capable_wrt(c, f->uid, f->gid, CAP_DAC_OVERRIDE) : capable_on(f, CAP_DAC_OVERRIDE);
    bool search = real_ids ? credentials_access_capable_wrt(c, f->uid, f->gid, CAP_DAC_READ_SEARCH) : capable_on(f, CAP_DAC_READ_SEARCH);
    if (override && (!(mask & DISK_MAY_EXEC) || dir || (mode & 0111))) return 0;
    if (search && !(mask & DISK_MAY_WRITE) && (!(mask & DISK_MAY_EXEC) || dir)) return 0;
    return -13;
}
int mnt_permission(const fat32_file_t* file, unsigned mask) {
    if (!file || !file->mount) return disk_permission(file, mask);
    struct mount* m = mount_by_id(file->mount);
    if (!m) return -5;
    if ((mask & DISK_MAY_WRITE) && readonly(m)) return -30;
    return mode_check(m, file, mask, false);
}
int mnt_access(const fat32_file_t* file, unsigned mask, bool effective_ids) {
    if (!file->mount) return disk_access(file, mask, effective_ids);
    struct mount* m = mount_by_id(file->mount);
    if (!m) return -5;
    if ((mask & DISK_MAY_WRITE) && readonly(m)) {
        uint32_t type = file->mode & S_IFMT;
        if (type == S_IFREG || type == S_IFDIR || type == S_IFLNK) return -30;
    }
    if ((mask & DISK_MAY_EXEC) && (m->flags & MS_NOEXEC) && (file->mode & S_IFMT) == S_IFREG) return -13;
    return mask ? mode_check(m, file, mask, !effective_ids) : 0;
}
int mnt_may_search(const char* directory) {
    if (!mount_path(directory)) { KPATH(full); root_target(directory, full); return disk_may_search(full); }   /* binds of root directories: their real path */
    fat32_file_t dir;
    if (!mnt_lookup(directory, &dir) || !dir.is_dir) return 0;
    if (!dir.mount) return disk_may_search(directory);
    return mnt_permission(&dir, DISK_MAY_EXEC);
}
static void parent_of(const char* path, char* parent) {
    strcpy(parent, path);
    unsigned end = strlen(parent);
    while (end > 1 && parent[end - 1] == '/') end--;
    while (end > 1 && parent[end - 1] != '/') end--;
    if (end > 1) end--;
    parent[end] = 0;
}
int mnt_parent_access(const char* path) {
    if (!mount_path(path)) { KPATH(full); root_target(path, full); return disk_parent_access(full); }
    TARGET(t); if (!translate(path, &t)) return -2;
    if (!t.fs) return disk_parent_access(t.full);
    if (!t.rest[0]) return -16;
    KPATH(parent); parent_of(path, parent);
    fat32_file_t dir;
    if (!mnt_lookup(parent, &dir)) return -2;
    if (!dir.is_dir) return -20;
    if (readonly(t.fs) || readonly(t.m)) return -30;
    return mode_check(t.fs, &dir, DISK_MAY_WRITE | DISK_MAY_EXEC, false);
}
int mnt_delete_access(const char* path, const fat32_file_t* victim) {
    if (victim && (victim->iflags & 0x30U)) return -1;   /* abi3b: immutable / append-only (kernel.c's disk_delete_access is this) */
    if (!mount_path(path)) { KPATH(full); root_target(path, full); return disk_delete_access(full, victim); }
    int error = mnt_parent_access(path); if (error) return error;
    TARGET(t); if (!translate(path, &t)) return -2;
    if (!t.fs) return disk_delete_access(t.full, victim);
    KPATH(parent); parent_of(path, parent);
    fat32_file_t dir; if (!mnt_lookup(parent, &dir)) return -2;
    uint32_t uid = mount_current_uid();
    if ((t.fs->ops->flags & MOUNT_POSIX) && (dir.mode & S_ISVTX) && victim && uid != victim->uid && uid != dir.uid && !capable_on(victim, CAP_FOWNER)) return -1;
    return 0;
}
int mnt_open_access(const fat32_file_t* file, uint64_t flags) {
    if ((file->iflags & 0x30U) && !(flags & 0x200000)) {   /* abi3b: Linux may_open (as vfs.c disk_open_access for the root) */
        bool writing = (flags & 3) != 0;
        if ((file->iflags & 0x10U) && (writing || (flags & 0x200))) return -1;
        if ((file->iflags & 0x20U) && ((writing && !(flags & 0x400)) || (flags & 0x200))) return -1;
    }
    if (!file->mount) return disk_open_access(file, flags);
    unsigned mask = 0, access = flags & 3;
    if (access != 1) mask |= DISK_MAY_READ;
    if (access) mask |= DISK_MAY_WRITE;
    if (flags & 0x200) mask |= DISK_MAY_WRITE;
    if ((flags & 0x200000) && !(flags & 0x200)) mask = 0;
    return mnt_permission(file, mask);
}
static bool mount_setid_pending;
int mnt_exec_access(const fat32_file_t* file) {
    if (!file->mount) return disk_exec_access(file);
    struct mount* m = mount_by_id(file->mount);
    if (!m) return -5;
    if (m->flags & MS_NOEXEC) return -13;
    if ((file->mode & S_IFMT) != S_IFREG) return -13;
    return mode_check(m, file, DISK_MAY_EXEC, false);
}
void mnt_exec_arm(const fat32_file_t* file) {
    if (!file->mount) { disk_exec_arm(file); return; }
    struct mount* m = mount_by_id(file->mount);
    if (!m || (m->flags & MS_NOSUID) || !(m->ops->flags & MOUNT_POSIX) || (file->mode & S_IFMT) != S_IFREG) return;
    bool set_uid = file->mode & S_ISUID, set_gid = (file->mode & S_ISGID) && (file->mode & 010);
    if (set_uid || set_gid) { credentials_exec_setid(set_uid, file->uid, set_gid, file->gid); mount_setid_pending = true; }
}
void mnt_exec_finished(void) {
    if (mount_setid_pending) { credentials_exec_setid(false, 0, false, 0); mount_setid_pending = false; }
    disk_exec_finished();
}

/* ---- stat, sync ---- */
bool mnt_stat(const fat32_file_t* file, struct memory_file* cache, struct linux_stat* st) {
    if (!file || !file->mount) return disk_stat(file, cache, st);
    struct mount* m = mount_by_id(file->mount);
    fat32_file_t now = *file;
    if (m && !m->dead && !now.detached) mnt_refresh_file(&now);
    memset(st, 0, sizeof(*st));
    st->dev = m ? m->dev_number : 0; st->ino = mount_identity(&now); st->nlink = now.detached ? 0 : now.nlink ? now.nlink : 1;
    st->mode = now.mode; st->uid = credentials_visible_id(now.uid, false); st->gid = credentials_visible_id(now.gid, true);
    st->rdev = now.rdev; st->size = (int64_t)now.size; st->block_size = 4096; st->blocks = (int64_t)now.blocks;
    int64_t mtime = now.mtime, ctime = now.ctime;
    if (cache) {
        st->size = (int64_t)cache->size;
        if (cache->dirty_pages || cache->metadata_dirty || cache->disk.detached) { mtime = (int64_t)cache->changed; if ((int64_t)cache->changed > ctime) ctime = (int64_t)cache->changed; }
        if ((int64_t)(cache->pages * 8) > st->blocks && cache->disk.detached) st->blocks = (int64_t)(cache->pages * 8);
    }
    st->atime = now.atime / 1000000000LL; st->atime_ns = (uint64_t)(now.atime % 1000000000LL);
    st->mtime = mtime / 1000000000LL; st->mtime_ns = (uint64_t)(mtime % 1000000000LL);
    st->ctime = ctime / 1000000000LL; st->ctime_ns = (uint64_t)(ctime % 1000000000LL);
    return true;
}
int mnt_seek_data(fat32_file_t* file, struct memory_file* cache, uint64_t offset, bool hole, uint64_t* result) {
    if (!file->mount) return disk_seek_data(file, cache, offset, hole, result);
    {   /* abi3b: tmpfs - the data pages are the cache: holes and punched pages show (LTP fallocate04/05; vfs.h maps
         * kernel.c's disk_seek_data here, so vfs.c's mounted-file branch is not what runs) */
        int memory_file_seek_data(struct memory_file* file, uint64_t offset, bool hole, uint64_t* result);
        struct memory_file* mount_file_cache(const fat32_file_t* disk, bool create);
        struct memory_file* data = mount_file_cache(file, true);
        if (data) return memory_file_seek_data(data, offset, hole, result);
    }
    uint64_t size = cache ? cache->size : file->size;
    if (offset >= size) return -6;
    *result = hole ? size : offset;
    return 0;
}
static int sync_mount(struct mount* m) {
    if (m->dead || m->bound || !m->ops || !m->ops->sync || readonly(m)) return 0;
    return m->ops->sync(m);
}
int mnt_sync(void) {
    int result = disk_sync();
    FOR_ALL_MOUNTS(m) if (sync_mount(m) < 0) result = -5;
    for (struct mount* m = orphans; m; m = m->next) if (sync_mount(m) < 0) result = -5;
    return result;
}
void mnt_writeback_complete(bool all, bool wrote) {
    disk_writeback_complete(all, wrote);
    if (all) { FOR_ALL_MOUNTS(m) sync_mount(m); for (struct mount* m = orphans; m; m = m->next) sync_mount(m); }
}
void mnt_commit_poll(void) { disk_commit_poll(); }
static int unmount_one(struct mount* m, bool force);
bool mount_write_through(const fat32_file_t* file) {
    struct mount* m = file->mount ? mount_by_id(file->mount) : NULL;
    return m && !m->dead && m->ops && ((m->ops->flags & MOUNT_FUSE) || (m->flags & MS_SYNCHRONOUS));
}
void mnt_shutdown(void) {
    /* FUSE daemons cannot be waited for while the machine stops: their mounts go dead first (no requests) */
    FOR_ALL_MOUNTS(m) if (m->ops && (m->ops->flags & MOUNT_FUSE)) m->dead = true;
    memory_file_writeback(true, 0, ~0ULL);
    for (struct mnt_namespace* ns = all_namespaces; ns; ns = ns->next_ns)
        for (;;) {   /* newest first: children before their parents (other namespaces' copies first, the initial one last) */
            struct mount* last = NULL;
            for (struct mount* m = ns->head; m; m = m->next) last = m;
            if (!last) break;
            unmount_from(ns, last, true);
        }
    while (orphans) { struct mount* m = orphans; orphans = m->next; m->sb_users = 0; sb_teardown(m, true); }
    disk_shutdown();
}
int mnt_vfs_fchmod(void* description, uint64_t mode);
int64_t mnt_vfs_call(struct registers* r);

/* ---- per-mount helpers for drivers ---- */
void mount_fill_times(fat32_file_t* file, int64_t atime, int64_t mtime, int64_t ctime) { file->atime = atime; file->mtime = mtime; file->ctime = ctime; }
bool mount_option(char** cursor, char* key, unsigned key_size, char* value, unsigned value_size) {
    char* p = *cursor;
    while (*p == ',') p++;
    if (!*p) return false;
    unsigned k = 0, v = 0; key[0] = value[0] = 0;
    while (*p && *p != ',' && *p != '=') { if (k + 1 < key_size) key[k++] = *p; p++; }
    key[k] = 0;
    if (*p == '=') { p++; while (*p && *p != ',') { if (v + 1 < value_size) value[v++] = *p; p++; } }
    value[v] = 0;
    *cursor = p;
    return true;
}

/* ---- mount(2) ---- */
/* A bind of /proc/PID/exe (crun and runc try one, read-only, to re-execute themselves from it instead of a memfd copy):
 * refused (EINVAL) here. An exec through such a mount could not keep its read-only identity for /proc/self/exe
 * afterwards (no mount references from the exe), so the runtime would copy itself forever; on EINVAL they fall back
 * to a sealed memfd, which execveat runs (kernel.c native_exec) and /proc/self/exe reopens. */
bool mount_proc_exe_source(const char* source) {
    if (!source || strncmp(source, "/proc/", 6)) return false;
    const char* p = source + 6;
    if (!strncmp(p, "self/", 5)) p += 5; else if (!strncmp(p, "thread-self/", 12)) p += 12;
    else { if (*p < '0' || *p > '9') return false; while (*p >= '0' && *p <= '9') p++; if (*p++ != '/') return false; }
    return !strcmp(p, "exe") || !strcmp(p, "exe/");
}
static int copy_user_string(uint64_t address, char* out, unsigned capacity) {
    for (unsigned i = 0; i < capacity; i++) {
        if (!accessible(address + i, 1, false)) return -14;
        out[i] = (char)uget8(address + i);
        if (!out[i]) return 0;
    }
    return -36;
}
extern const struct mount_ops tmpfs_mount_ops, overlay_mount_ops;
static const struct mount_ops* const types[] = {&vfat_mount_ops, &exfat_mount_ops, &iso9660_mount_ops, &fuse_mount_ops, &fuseblk_mount_ops, &tmpfs_mount_ops, &overlay_mount_ops};
static const struct mount_ops* type_named(const char* name) {
    if (!strcmp(name, "msdos") || !strcmp(name, "fat")) name = "vfat";
    if (!strncmp(name, "fuse.", 5)) name = "fuse";
    if (!strncmp(name, "fuseblk.", 8)) name = "fuseblk";
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++) if (types[i] && types[i]->name && !strcmp(types[i]->name, name)) return types[i];
    return NULL;
}
__attribute__((weak)) const struct mount_ops vfat_mount_ops = {0};
__attribute__((weak)) const struct mount_ops exfat_mount_ops = {0};
__attribute__((weak)) const struct mount_ops iso9660_mount_ops = {0};
__attribute__((weak)) const struct mount_ops fuse_mount_ops = {0};
__attribute__((weak)) const struct mount_ops fuseblk_mount_ops = {0};
__attribute__((weak)) const struct mount_ops tmpfs_mount_ops = {0};
__attribute__((weak)) const struct mount_ops overlay_mount_ops = {0};
static void basename_of(const char* path, char* out) {
    const char* base = path + strlen(path);
    while (base > path && base[-1] != '/') base--;
    strncpy(out, *base ? base : "/", 255); out[255] = 0;
}
static bool user_media_target(const char* path, char* parent_out) {
    static const char* const roots[2] = {"/media/" DESKTOP_USER "/", "/run/media/" DESKTOP_USER "/"};
    for (unsigned i = 0; i < 2; i++) {
        unsigned n = strlen(roots[i]);
        if (!strncmp(path, roots[i], n) && path[n] && !s_strchr(path + n, '/') && strcmp(path + n, ".") && strcmp(path + n, "..")) { strncpy(parent_out, roots[i], FAT32_PATH_MAX); parent_out[n - 1] = 0; return true; }
    }
    return false;
}
static int ensure_directory(const char* path) {   /* kernel-created mount points (udisks style) */
    fat32_file_t f;
    if (mnt_lookup(path, &f)) return f.is_dir ? 0 : -20;
    KPATH(parent); parent_of(path, parent);
    if (strcmp(parent, "/")) { int e = ensure_directory(parent); if (e) return e; }
    int e = mnt_create_node(path, S_IFDIR | 0755, 0, NULL, &f);
    if (!e && !f.mount) disk_file_touch(&f);
    return e;
}
static uint64_t new_anonymous_dev(void) { return storage_linux_dev(0, anonymous_minor++); }
static void options_text(struct mount* m, char* out, unsigned capacity, bool super) {
    out[0] = 0;
    strcat(out, readonly(m) ? "ro" : "rw");
    if (!super) {
        if (m->flags & MS_NOSUID) strcat(out, ",nosuid");
        if (m->flags & MS_NODEV) strcat(out, ",nodev");
        if (m->flags & MS_NOEXEC) strcat(out, ",noexec");
        if (m->flags & MS_SYNCHRONOUS) strcat(out, ",sync");
        if (m->flags & MS_DIRSYNC) strcat(out, ",dirsync");
        if (m->flags & MS_NOATIME) strcat(out, ",noatime");   /* abi3b: Linux show_mnt_opts order */
        if (m->flags & MS_NODIRATIME) strcat(out, ",nodiratime");
        if (!(m->flags & (MS_NOATIME | MS_STRICTATIME))) strcat(out, ",relatime");
        if (m->flags & MS_NOSYMFOLLOW) strcat(out, ",nosymfollow");
        return;
    }
    if (m->options[0] && strlen(out) + 1 + strlen(m->options) < capacity) { strcat(out, ","); strcat(out, m->options); }
}
static struct mount* find_in(struct mnt_namespace* ns, const char* path, const struct mount* except) {
    struct mount* best = NULL;
    for (struct mount* m = ns->head; m; m = m->next)
        if (m != except && !m->detached && prefix_of(m, path) && (!best || m->path_length >= best->path_length)) best = m;
    return best;
}
/* abi3b: Linux touch_mnt_namespace - a mount, unmount, move, remount or propagation change: /proc/[self/]mounts and
 * mountinfo opened before it poll EPOLLPRI|EPOLLERR until read again (proc.c proc_handle_ready; LTP epoll_wait10). */
static void touch_namespace(struct mnt_namespace* ns) { ns->event++; event_source_changed(ns, 2 | 8); }
uint64_t mount_namespace_event(void** source) { struct mnt_namespace* ns = mntns_now(); *source = ns; return ns->event; }
static int attach_to(struct mnt_namespace* ns, struct mount* m, const char* target) {
    if (ns->total >= MAX_MOUNTS) return -12;
    strcpy(m->path, target); m->path_length = strlen(target);
    basename_of(target, m->root_name);
    m->id = next_id++; if (next_id >= (1U << 19)) next_id = 2;
    struct mount* parent = find_in(ns, target, NULL); m->parent = parent ? parent->id : 1;
    m->next = NULL;
    struct mount** link = &ns->head; while (*link) link = &(*link)->next;
    *link = m; ns->total++;
    if (m->virtual_mount) ns->virtual_count++;
    touch_namespace(ns);
    return 0;
}
static int attach(struct mount* m, const char* target) { return attach_to(mntns_now(), m, target); }
static void unlink_from(struct mnt_namespace* ns, struct mount* m) {
    for (struct mount** link = &ns->head; *link; link = &(*link)->next)
        if (*link == m) { *link = m->next; ns->total--; if (m->virtual_mount) ns->virtual_count--; touch_namespace(ns); break; }
}
/* ---- cont3 proc pidns view BEGIN: a proc entry's pid namespace (Linux: the procfs instance's) ---- */
static void entry_free(struct mount* m) {   /* an entry that is not a superblock's own (binds, copies, virtual views) */
    if (m->pid_view) pid_namespace_release(m->pid_view);
    arena_free((uint64_t)m, sizeof(*m));
}
struct pid_namespace* mount_proc_view(const char* path) {   /* NULL: the initial namespace (the kernel's own numbering) */
    if (!mntns_now()->virtual_count || !path || path[0] != '/') return NULL;
    struct mount* m = mount_find(path, NULL);
    return m && m->virtual_mount ? m->pid_view : NULL;
}
/* ---- cont3 proc pidns view END ---- */
static void free_mount(struct mount* m) {
    if (m->part) { if (m->part->holders) m->part->holders--; block_put(m->part->dev); m->part = NULL; }
    arena_free((uint64_t)m, sizeof(*m));
}
/* A superblock with no entry left and no open file, mapping or working directory on it: the driver instance goes. */
static void sb_teardown(struct mount* sb, bool force) {
    if (!sb->dead) memory_file_writeback(true, 0, ~0ULL);
    memory_file_forget_mount(sb->id);
    if (sb->ops && sb->ops->unmount) sb->ops->unmount(sb, force || sb->dead);
    free_mount(sb);
}
static void orphan_remove(struct mount* sb) {
    for (struct mount** link = &orphans; *link; link = &(*link)->next) if (*link == sb) { *link = sb->next; break; }
    sb->orphan = false;
}
static void sb_put(struct mount* sb, bool force) {   /* an entry using sb went away */
    if (!sb->sb_users) panic("mount superblock reference underflow");
    if (--sb->sb_users) return;
    if (!sb->orphan) return;   /* its own entry is still attached somewhere */
    if (kernel_mount_busy(sb->id) && !force) return;   /* reaped later (reap_detached) */
    orphan_remove(sb); sb_teardown(sb, force);
}
/* Remove an entry from its namespace: a bind or copy drops its superblock reference; a superblock's own entry stays
 * alive as an orphan while copies elsewhere use it. */
static int unmount_from(struct mnt_namespace* ns, struct mount* m, bool force) {
    if (m->created_dir && ns == &init_mntns) {   /* udisks-style mount point under /media/<user> */
        if (!m->dead && !m->bound) memory_file_writeback(true, 0, ~0ULL);
        fat32_file_t gone; KPATH(path); strcpy(path, m->path);
        unlink_from(ns, m); m->created_dir = false;
        if (!mount_find(path, NULL) || !mount_path(path)) { if (!mnt_detach_path(path, &gone) && gone.detached) mnt_dispose_file(&gone); }
    } else unlink_from(ns, m);
    if (!m->virtual_mount) { vga_print("[64] MOUNT unmounted "); vga_print(m->path); vga_print("\n"); }
    if (m->bound) { struct mount* sb = m->bound; entry_free(m); sb_put(sb, force); return 0; }
    if (m->ops && !m->virtual_mount) {   /* a superblock's own entry */
        if (m->sb_users > 1 || (kernel_mount_busy(m->id) && !force)) { m->sb_users--; m->orphan = true; m->next = orphans; orphans = m; return 0; }
        m->sb_users = 0; sb_teardown(m, force); return 0;
    }
    entry_free(m);   /* a bind of a root-filesystem directory or a virtual view */
    return 0;
}
static int unmount_one(struct mount* m, bool force) { return unmount_from(mntns_now(), m, force); }
static bool below(struct mnt_namespace* ns, const struct mount* c, const struct mount* m) {   /* c hangs below m (parent chain) */
    unsigned id = c->parent;
    for (unsigned depth = 0; id > 1 && depth < MAX_MOUNTS; depth++) {
        if (id == m->id) return true;
        struct mount* p = NULL; for (struct mount* x = ns->head; x; x = x->next) if (x->id == id) p = x;
        if (!p) return false;
        id = p->parent;
    }
    return false;
}
static void reap_detached(void) {
    struct mnt_namespace* ns = mntns_now();
    for (struct mount* m = ns->head; m;) {
        struct mount* next = m->next;
        if (m->detached && (m->bound || m->sb_users > 1 || !kernel_mount_busy(m->id))) {
            bool children = false;
            for (struct mount* c = ns->head; c; c = c->next) if (c != m && c->parent == m->id && !c->detached) children = true;
            if (!children) { unmount_from(ns, m, false); next = ns->head; }   /* the list changed: start again */
        }
        m = next;
    }
    for (struct mount* sb = orphans; sb;) {   /* superblocks whose last user was busy */
        struct mount* next = sb->next;
        if (!sb->sb_users && !kernel_mount_busy(sb->id)) { orphan_remove(sb); sb_teardown(sb, false); next = orphans; }
        sb = next;
    }
}
static bool user_may_mount_block(struct block_partition* part, const char* target, uint64_t flags, char* parent) {
    if (mount_current_uid() != DESKTOP_UID) return false;
    struct block_device* dev = part->dev;
    if (!dev->hotplug || !dev->kind || (strcmp(dev->kind, "USB") && strcmp(dev->kind, "UAS") && strcmp(dev->kind, "loop"))) return false;
    if ((flags & (MS_NOSUID | MS_NODEV)) != (MS_NOSUID | MS_NODEV)) return false;
    return user_media_target(target, parent);
}
/* ---- privileges (Linux: CAP_SYS_ADMIN in the user namespace that owns the mount namespace; FS_USERNS_MOUNT types
 * only for a non-initial owner, nodev forced on their new superblocks) ---- */
static bool ns_admin(void) { return credentials_capable(credentials_current(), mntns_now()->owner, CAP_SYS_ADMIN); }
static bool in_user_namespace_mount(void) { return mntns_now()->owner != NULL && !capable(CAP_SYS_ADMIN); }
static struct mount* entry_at(const char* path) {   /* the topmost entry mounted exactly at path */
    struct mount* m = NULL;
    for (struct mount* c = mounts; c; c = c->next) if (!c->detached && !strcmp(c->path, path)) m = c;
    return m;
}
static bool stat_path(const char* path, struct linux_stat* st) { return kernel_resolved_stat(path, NULL, true, st) == 0; }
/* The kernel views a virtual mount shows, by type */
static const char* virtual_root(const char* type) {
    if (!strcmp(type, "proc")) return "/proc";
    if (!strcmp(type, "sysfs")) return "/sys";
    if (!strcmp(type, "devpts")) return "/dev/pts";
    if (!strcmp(type, "devtmpfs")) return "/dev";
    return NULL;
}
static const struct mount_ops virtual_ops = {.name = "virtual", .flags = MOUNT_VIRTUAL | MOUNT_USERNS};
int cgroup_ns_root_path(char* out, unsigned capacity);   /* cgroup.c: the caller's cgroup namespace root below /sys/fs/cgroup */
static int virtual_options(const char* type, char* data) {   /* accepted options of the virtual types (Linux names) */
    char* cursor = data; char key[32], value[64];
    while (mount_option(&cursor, key, sizeof(key), value, sizeof(value))) {
        if (!strcmp(type, "proc") && (!strcmp(key, "hidepid") || !strcmp(key, "gid") || !strcmp(key, "subset"))) continue;
        if (!strcmp(type, "devpts") && (!strcmp(key, "newinstance") || !strcmp(key, "ptmxmode") || !strcmp(key, "mode") || !strcmp(key, "gid") || !strcmp(key, "uid") || !strcmp(key, "max"))) continue;
        if (!strcmp(type, "cgroup2") && (!strcmp(key, "nsdelegate") || !strcmp(key, "memory_recursiveprot") || !strcmp(key, "favordynmods") || !strcmp(key, "memory_localevents") || !strcmp(key, "pids_localevents"))) continue;
        if (!strcmp(type, "devtmpfs") && (!strcmp(key, "mode") || !strcmp(key, "size") || !strcmp(key, "nr_inodes"))) continue;
        return -22;
    }
    return 0;
}
static int mount_virtual(const char* source, const char* target, const char* type, uint64_t flags, char* data) {
    const char* root = virtual_root(type); KPATH(view);
    if (!strcmp(type, "cgroup2")) {
        strcpy(view, "/sys/fs/cgroup"); char tail[1024]; int n = cgroup_ns_root_path(tail, sizeof(tail));
        if (n < 0) return n;
        if (strcmp(tail, "/")) { if (strlen(view) + strlen(tail) >= FAT32_PATH_MAX) return -36; strcat(view, tail); }
    } else strcpy(view, root);
    int e = virtual_options(type, data); if (e) return e;
    struct mount* m = (void*)arena_alloc(sizeof(*m)); if (!m) return -12;
    memset(m, 0, sizeof(*m));
    m->ops = &virtual_ops; m->virtual_mount = true; strcpy(m->subdir, view);
    m->flags = flags & ~(MS_REMOUNT | MS_BIND | MS_MOVE | MS_REC | MS_SILENT | MS_PROPAGATION | MS_KERNMOUNT);
    if (in_user_namespace_mount() && strcmp(type, "devpts")) m->flags |= MS_NODEV;
    m->owner = ~0U;
    strncpy(m->type, type, sizeof(m->type) - 1); strncpy(m->source, source && source[0] ? source : type, sizeof(m->source) - 1);
    strncpy(m->options, data, sizeof(m->options) - 1);
    m->dev_number = !strcmp(type, "proc") ? 7 : !strcmp(type, "sysfs") ? 12 : !strcmp(type, "devpts") ? 11 : !strcmp(type, "cgroup2") ? CGROUP_DEV : 9;
    if ((e = attach(m, target))) { arena_free((uint64_t)m, sizeof(*m)); return e; }
    struct pid_namespace* space = task_pid_namespace();   /* cont3 proc pidns view: the mounter's */
    if (!strcmp(type, "proc") && space && space != pid_namespace_root()) { m->pid_view = space; pid_namespace_retain(space); }
    return 0;
}
extern const struct mount_ops tmpfs_mount_ops;
static int mount_new(const char* source, const char* target, const char* type, uint64_t flags, char* data, bool kernel) {
    char empty[1] = ""; if (!data) data = empty;
    bool is_virtual = virtual_root(type) || !strcmp(type, "cgroup2");
    const struct mount_ops* ops = is_virtual ? &virtual_ops : !strcmp(type, "mqueue") ? &tmpfs_mount_ops : type_named(type);
    if (!ops || (!is_virtual && !ops->mount)) return -19;   /* ENODEV: unknown filesystem type */
    struct block_partition* part = NULL;
    if (ops->flags & MOUNT_NEEDS_BLOCK) {
        if (!source || !source[0]) return -15;        /* ENOTBLK */
        KPATH(path); strcpy(path, source); struct open_file* bound = NULL;
        int error = kernel ? 0 : kernel_path_at((uint64_t)-100, path, true, &bound);
        if (error) return error;
        int device = device_lookup(path);
        {   /* a kernel link (/dev/<vg>/<lv>, /dev/disk/by-*: fstab at boot is not resolved above): its device */
            int device_readlink(unsigned device, char* target, unsigned capacity); char target[96];
            if (device >= 0 && device_readlink((unsigned)device, target, sizeof(target)) > 0) {
                const char* p = target; while (!strncmp(p, "../", 3)) p += 3;
                char again[112] = "/dev/"; strcat(again, p); device = device_lookup(again);
            }
        }
        if (device < 0) { struct linux_stat st; return kernel_resolved_stat(path, bound, true, &st) ? -2 : -15; }
        part = storage_partition((unsigned)device);
        if (!part) return -15;
        if (part->dev->removed) return -6;
        if (part->holders) return -16;               /* mounted elsewhere or opened exclusively */
        if (part->dev->read_only) flags |= MS_RDONLY;
    }
    KPATH(parent); bool created = false;
    if (!kernel && !capable(CAP_SYS_ADMIN)) {
        if (part && user_may_mount_block(part, target, flags, parent) && (ops->flags & MOUNT_USER_OK)) {
            fat32_file_t f;
            if (!mnt_lookup(target, &f)) {
                fat32_file_t pdir;
                if (!mnt_lookup(parent, &pdir)) { int e = ensure_directory(parent); if (e) return e; }
                int e = ensure_directory(target); if (e) return e;
                created = true;
            }
        } else if (ns_admin() && (ops->flags & MOUNT_USERNS)) {
            /* root of the user namespace that owns this mount namespace: proc, sysfs, cgroup2, devpts, tmpfs, mqueue,
             * overlay; their new superblocks are nodev (Linux SB_I_NODEV for user-namespace mounts). proc needs
             * CAP_SYS_ADMIN over the owner of the caller's pid namespace, sysfs over its network namespace's. */
            struct user_namespace* nsobj_owner(unsigned type, unsigned slot);
            if (!strcmp(type, "proc") && !credentials_capable(credentials_current(), task_pid_namespace()->owner, CAP_SYS_ADMIN)) return -1;
            if (!strcmp(type, "sysfs")) { uint32_t* slot = task_nsobj_slot(NSOBJ_NET); if (!credentials_capable(credentials_current(), slot ? nsobj_owner(NSOBJ_NET, *slot) : NULL, CAP_SYS_ADMIN)) return -1; }
            if (!is_virtual) flags |= MS_NODEV;
        } else if (!(ops->flags & MOUNT_FUSE)) return -1;   /* EPERM */
    }
    struct linux_stat st;
    if (!stat_path(target, &st)) return -2;
    if ((st.mode & S_IFMT) != S_IFDIR) return -20;
    if (is_virtual) return mount_virtual(source, target, type, flags, data);
    struct mount* m = (void*)arena_alloc(sizeof(*m));
    if (!m) return -12;
    memset(m, 0, sizeof(*m));
    m->ops = ops; m->part = part; m->flags = flags & ~(MS_REMOUNT | MS_BIND | MS_MOVE | MS_REC | MS_SILENT | MS_PROPAGATION | MS_KERNMOUNT);
    m->owner = kernel || capable(CAP_SYS_ADMIN) || ns_admin() ? ~0U : mount_current_uid();
    m->created_dir = created; m->sb_users = 1;
    strncpy(m->type, type, sizeof(m->type) - 1); strncpy(m->source, source && source[0] ? source : "none", sizeof(m->source) - 1);
    m->dev_number = part ? storage_linux_dev(part->major, part->minor) : new_anonymous_dev();
    strcpy(m->path, target);   /* drivers may log it */
    m->id = next_id;           /* MOUNT_INO during the driver's mount (attach assigns the same) */
    if (part) { part->holders++; block_get(part->dev); }
    char* options = kalloc(4096);   /* overlay layer lists run long (Linux: a page) */
    if (!options) { if (part) { part->holders--; block_put(part->dev); } arena_free((uint64_t)m, sizeof(*m)); return -12; }
    strncpy(options, data ? data : "", 4095); options[4095] = 0;
    int error = ops->mount(m, options);
    kfree(options, 4096);
    if (error) {
        if (part) { part->holders--; block_put(part->dev); }
        arena_free((uint64_t)m, sizeof(*m));
        if (created) { fat32_file_t gone; if (!mnt_detach_path(target, &gone) && gone.detached) mnt_dispose_file(&gone); }
        return error;
    }
    if ((error = attach(m, target))) { ops->unmount(m, true); free_mount(m); return error; }
    vga_print("[64] MOUNT "); vga_print(m->source); vga_print(" on "); vga_print(m->path); vga_print(" type "); vga_print(m->type);
    vga_print(readonly(m) ? " (ro)\n" : " (rw)\n");
    return 0;
}
/* A new entry showing the same thing as `from` (a bind of its root or a copy into another namespace). */
static struct mount* clone_entry(const struct mount* from) {
    struct mount* c = (void*)arena_alloc(sizeof(*c)); if (!c) return NULL;
    *c = *from; c->next = NULL; c->part = NULL; c->created_dir = false; c->orphan = false; c->sb_users = 0; c->detached = false;
    if (from->ops && !from->bound && !from->virtual_mount) { c->bound = (struct mount*)from; c->subdir[0] = 0; }
    if (c->bound) c->bound->sb_users++;
    if (c->pid_view) pid_namespace_retain(c->pid_view);   /* cont3 proc pidns view */
    return c;
}
static bool virtual_source(const char* path, char* view) {   /* a kernel path (proc, sys, dev, cgroupfs) and its view */
    const char* v = mount_virtual_path(path, view);
    if (v != view) strcpy(view, path);
    return proc_path(view) || device_lookup(view) >= 0 || cgroupfs_path(view) || !strcmp(view, "/dev");
}
static bool locked_below(const char* path) {   /* a locked entry hides something below path (Linux has_locked_children) */
    unsigned n = strlen(path);
    for (struct mount* c = mounts; c; c = c->next)
        if (!c->detached && c->locked && !strncmp(c->path, path, n) && (n == 1 || c->path[n] == '/') && strlen(c->path) > n) return true;
    return false;
}
static int bind_one(const char* source, const char* target, uint64_t flags, struct mount* source_entry, bool directory) {
    struct mount* m;
    if (source_entry && !strcmp(source_entry->path, source)) {   /* a mount root: the same filesystem view */
        m = clone_entry(source_entry); if (!m) return -12;
    } else {
        m = (void*)arena_alloc(sizeof(*m)); if (!m) return -12;
        memset(m, 0, sizeof(*m));
        KPATH(view);
        if (virtual_source(source, view)) {
            m->ops = &virtual_ops; m->virtual_mount = true; strcpy(m->subdir, view);
            strcpy(m->type, !strncmp(view, "/proc", 5) ? "proc" : cgroupfs_path(view) ? "cgroup2" : !strncmp(view, "/sys", 4) ? "sysfs" : "devtmpfs");
            m->dev_number = !strncmp(view, "/proc", 5) ? 7 : cgroupfs_path(view) ? CGROUP_DEV : !strncmp(view, "/sys", 4) ? 12 : 9;
            if (source_entry) m->flags = source_entry->flags;
            if (source_entry && source_entry->virtual_mount && (m->pid_view = source_entry->pid_view)) pid_namespace_retain(m->pid_view);   /* cont3 */
        } else {
            TARGET(st); bool inside = translate(source, &st);
            if (inside && st.fs) { m->bound = st.fs; strcpy(m->subdir, st.rest); m->ops = st.fs->ops; m->dev_number = st.fs->dev_number; st.fs->sb_users++; strcpy(m->type, st.fs->type); }
            else { m->bound = NULL; m->ops = NULL; const char* full = inside ? st.full : source; strcpy(m->subdir, full[0] == '/' ? full + 1 : full); m->dev_number = 1; strcpy(m->type, disk_posix() ? "ext4" : "vfat"); }
            if (inside && st.m) { m->flags = st.m->flags & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME | MS_RELATIME | MS_STRICTATIME); m->lock_flags = st.m->lock_flags; }
        }
        strncpy(m->source, source_entry ? source_entry->source : source, sizeof(m->source) - 1);
        if (source_entry && !m->virtual_mount) strncpy(m->options, mount_superblock(source_entry)->options, sizeof(m->options) - 1);
    }
    m->locked = false; m->propagation = 0; m->group = 0; m->master = 0;
    {   /* abi3b: Linux clone_mnt - a bind of a shared mount is its peer, of a slave a slave of the same master */
        struct mount* from = source_entry ? source_entry : mount_find(source, NULL);
        if (from && !from->detached && (from->propagation == 1 || from->propagation == 2)) { m->propagation = from->propagation; m->group = from->propagation == 1 ? from->group : 0; m->master = from->master; m->propagation_shared = from->propagation == 1; }
    }
    m->flags |= flags & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NODIRATIME | MS_NOSYMFOLLOW);   /* abi3b: + nodiratime, nosymfollow, atime (open_tree + mount_setattr) */
    if (flags & (MS_NOATIME | MS_STRICTATIME | MS_RELATIME)) m->flags = (m->flags & ~(MS_NOATIME | MS_STRICTATIME | MS_RELATIME)) | (flags & (MS_NOATIME | MS_STRICTATIME | MS_RELATIME));
    m->file_bind = !directory; m->owner = ~0U;
    int error = attach(m, target);
    if (error) { if (m->bound) sb_put(m->bound, false); entry_free(m); return error; }
    return 0;
}
static int mount_bind(const char* source, const char* target, uint64_t flags) {
    if (!ns_admin()) return -1;
    struct linux_stat ss, ts;
    if (!stat_path(source, &ss) || !stat_path(target, &ts)) return -2;
    bool directory = (ss.mode & S_IFMT) == S_IFDIR;
    if (directory != ((ts.mode & S_IFMT) == S_IFDIR)) return -20;
    struct mount* source_entry = mount_find(source, NULL);
    if (source_entry && source_entry->propagation == 3) return -22;            /* MS_UNBINDABLE */
    if (!(flags & MS_REC) && locked_below(source)) return -22;                  /* would reveal what locked mounts cover */
    int error = bind_one(source, target, flags, source_entry, directory);
    if (error || !(flags & MS_REC) || !directory) return error;
    /* MS_REC: the mounts below the source come along, at the same place below the target */
    unsigned n = strlen(source), count = mount_total;
    struct mount* list[MAX_MOUNTS]; unsigned k = 0;
    for (struct mount* c = mounts; c && k < count && k < MAX_MOUNTS; c = c->next)
        if (!c->detached && c->path_length > n && !strncmp(c->path, source, n) && (n == 1 || c->path[n] == '/') && c->propagation != 3) list[k++] = c;
    for (unsigned i = 0; i < k; i++) {
        KPATH(at); const char* tail = list[i]->path + (n == 1 ? 0 : n);
        if (strlen(target) + strlen(tail) >= FAT32_PATH_MAX) return -36;
        strcpy(at, strcmp(target, "/") ? target : ""); strcat(at, tail);
        struct linux_stat cs; bool dir = stat_path(list[i]->path, &cs) && (cs.mode & S_IFMT) == S_IFDIR;
        struct mount* copy = clone_entry(list[i]); if (!copy) return -12;
        copy->locked = false; copy->file_bind = !dir;
        if ((error = attach(copy, at))) { if (copy->bound) sb_put(copy->bound, false); entry_free(copy); return error; }
    }
    return 0;
}
static int mount_move(const char* source, const char* target) {
    if (!ns_admin()) return -1;
    struct mount* m = entry_at(source);
    if (!m) return -22;
    if (m->locked) return -22;
    struct linux_stat st; if (!stat_path(target, &st)) return -2;
    if (((st.mode & S_IFMT) == S_IFDIR) == m->file_bind) return -20;
    if (prefix_of(m, target)) return -40;          /* into itself */
    unsigned old_length = m->path_length;
    for (struct mount* c = mounts; c; c = c->next)  /* children move along */
        if (c != m && !strncmp(c->path, m->path, old_length) && c->path[old_length] == '/') {
            KPATH(tail); strcpy(tail, c->path + old_length);
            if (strlen(target) + strlen(tail) >= FAT32_PATH_MAX) return -36;
            strcpy(c->path, target); strcat(c->path, tail); c->path_length = strlen(c->path);
        }
    strcpy(m->path, target); m->path_length = strlen(target); basename_of(target, m->root_name);
    struct mount* parent = find_in(mntns_now(), target, m); m->parent = parent ? parent->id : 1;
    return 0;
}
#define LOCKABLE (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC)
static int remount(const char* target, uint64_t flags, char* data) {
    if (!ns_admin()) return -1;
    struct mount* m = entry_at(target);
    if (!m && !strcmp(target, "/") && !mount_find("/", NULL)) {    /* the root filesystem: read-only switch only through the driver */
        if (!capable(CAP_SYS_ADMIN)) return -1;
        if ((flags & MS_RDONLY) == (disk_is_readonly() ? MS_RDONLY : 0)) return 0;
        return flags & MS_RDONLY ? (mnt_sync() ? -5 : 0) : -30;
    }
    if (!m) return -22;
    uint64_t keep = MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_SYNCHRONOUS | MS_DIRSYNC | MS_NOATIME | MS_NODIRATIME | MS_RELATIME | MS_STRICTATIME | MS_LAZYTIME | MS_NOSYMFOLLOW;   /* abi3b: + nosymfollow */
    if (m->lock_flags & ~flags & LOCKABLE) return -1;   /* a locked mount keeps ro/nosuid/nodev/noexec (Linux MNT_LOCK_*) */
    if (in_user_namespace_mount() && (m->flags & MS_NODEV) && !(flags & MS_NODEV) && !m->virtual_mount) return -1;
    if (flags & MS_BIND) { m->flags = (m->flags & ~keep) | (flags & keep); return 0; }   /* per-mount flags only */
    struct mount* sb = mount_superblock(m);
    bool to_ro = (flags & MS_RDONLY) && !(m->flags & MS_RDONLY), to_rw = !(flags & MS_RDONLY) && (m->flags & MS_RDONLY);
    if (to_rw && m->part && m->part->dev->read_only) return -13;
    if (to_ro) { memory_file_writeback(true, 0, ~0ULL); if (sync_mount(m) < 0) return -5; }
    char no_options[1] = "";   /* abi3b: drivers parse the option string (tmpfs dereferenced NULL: fspick + CMD_RECONFIGURE ro) */
    if (sb && sb->ops && !sb->virtual_mount && sb->ops->remount && (to_ro || to_rw || (data && data[0]))) { int e = sb->ops->remount(sb, flags, data ? data : no_options); if (e) return e; }
    m->flags = (m->flags & ~keep) | (flags & keep);
    touch_namespace(mntns_now());
    return 0;
}
static int resolve_target(uint64_t address, char* path, bool follow) {
    int error = kernel_user_path(address, path); if (error) return error;
    if (!path[0]) return -2;
    struct open_file* bound = NULL;
    error = kernel_path_at((uint64_t)-100, path, follow, &bound); if (error) return error;
    {   /* abi3b: a magic link to an O_PATH descriptor of a link is no mount point (Linux: ENOENT; LTP mount08) */
        struct proc_handle* kernel_file_proc(struct open_file* f); bool proc_handle_link_itself(struct proc_handle* handle);
        if (bound && proc_handle_link_itself(kernel_file_proc(bound))) return -2;
    }
    return 0;
}
static int do_umount(const char* path, unsigned flags) {
    reap_detached();
    if (flags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -22;
    if ((flags & MNT_EXPIRE) && (flags & (MNT_FORCE | MNT_DETACH))) return -22;
    struct mount* m = entry_at(path);
    if (!m && mntns_now()->pivoted_id && !strcmp(path, mntns_now()->pivoted_from)) {   /* runc/crun: fchdir(old root fd), umount2(".") */
        m = mount_by_id(mntns_now()->pivoted_id);
        if (m && m->detached) m = NULL;
    }
    if (!m) return -22;                                    /* not a mount point */
    if (!ns_admin() && (m->owner == ~0U || m->owner != mount_current_uid())) return -1;
    if (m->locked) return -22;                             /* MNT_LOCKED: only with the mount above it */
    if (flags & MNT_EXPIRE) return -11;
    struct mnt_namespace* ns = mntns_now();
    bool children = false;
    for (struct mount* c = mounts; c; c = c->next) if (c != m && !c->detached && below(ns, c, m)) children = true;
    if (flags & MNT_DETACH) {
        for (struct mount* c = mounts; c; c = c->next) if (c != m && below(ns, c, m)) c->detached = true;
        m->detached = true;
        if ((flags & MNT_FORCE) && m->ops && (m->ops->flags & MOUNT_FUSE) && m->ops->unmount) m->dead = true;
        reap_detached();
        return 0;
    }
    if (children) return -16;
    if ((flags & MNT_FORCE) && m->ops && (m->ops->flags & MOUNT_FUSE)) m->dead = true;   /* abort the connection */
    struct mount* sb = mount_superblock(m);
    bool last = !m->virtual_mount && sb && sb->ops && sb->sb_users <= 1;   /* this entry is all that keeps it */
    if (last) {
        memory_file_writeback(true, 0, ~0ULL);
        if (kernel_mount_busy(sb->id)) { if (m->dead && (flags & MNT_FORCE)) { m->detached = true; return 0; } return -16; }
        if (!sb->dead && sync_mount(sb) < 0 && !(flags & MNT_FORCE)) return -5;
    }
    return unmount_one(m, (flags & MNT_FORCE) != 0);
}
/* pivot_root(new_root, put_old) in the caller's mount namespace (Linux rules): new_root a mount point other than the
 * current root, put_old at or below it; every other mount (and the root filesystem itself) moves below put_old, the
 * roots and working directories of the namespace's tasks that were the old root become new_root. put_old ==
 * new_root stacks the old root on top of new_root ("pivot_root . ." then umount2(".", MNT_DETACH)). */
bool filesystem_pivot(struct filesystem_state* state, const char* old_root, struct open_file* new_root);
struct open_file* kernel_directory_open(const char* path, int* error);
void kernel_directory_close(struct open_file* f);
static int pivot_root(const char* new_root, const char* put_old) {
    if (!ns_admin()) return -1;
    struct mnt_namespace* ns = mntns_now();
    const char* old_root = filesystem_path(filesystem_current(), true);
    struct linux_stat a, b;
    if (!stat_path(new_root, &a) || !stat_path(put_old, &b)) return -2;
    if ((a.mode & S_IFMT) != S_IFDIR || (b.mode & S_IFMT) != S_IFDIR) return -20;
    {   /* abi3b: Linux checks "on the same filesystem" (EBUSY) before "not a mount point" (EINVAL; LTP pivot_root01) */
        struct mount* new_mnt = mount_find(new_root, NULL); struct mount* root_mnt = mount_find(old_root, NULL); struct mount* old_mnt = mount_find(put_old, NULL);
        if (new_mnt == root_mnt || old_mnt == root_mnt) return -16;
    }
    struct mount* root_entry = entry_at(new_root);
    if (!root_entry || !strcmp(new_root, old_root)) return -22;   /* new_root must be a mount point, not the current root */
    unsigned n = strlen(new_root);
    if (strncmp(put_old, new_root, n) || (put_old[n] && put_old[n] != '/')) return -22;   /* put_old below new_root */
    struct mount* old_entry = strcmp(old_root, "/") ? entry_at(old_root) : NULL;
    if (strcmp(old_root, "/") && !old_entry) return -22;            /* the current root must be a mount point */
    if (root_entry->propagation == 1 || ns->root_propagation == 1) return -22;   /* shared: Linux refuses (EINVAL) */
    int error; struct open_file* directory = kernel_directory_open(new_root, &error); if (!directory) return error;
    /* the entries of the old tree (not below new_root) move below put_old, after the new root's own, in their order */
    unsigned rn = strlen(old_root), pn = strlen(put_old);
    struct mount* moved[MAX_MOUNTS]; unsigned k = 0;
    for (struct mount* c = ns->head; c && k < MAX_MOUNTS; c = c->next) {
        if (c->detached) continue;
        bool in_new = !strncmp(c->path, new_root, n) && (!c->path[n] || c->path[n] == '/') && c != old_entry;
        bool in_old = rn == 1 || (!strncmp(c->path, old_root, rn) && (!c->path[rn] || c->path[rn] == '/'));
        if (in_new || !in_old) continue;
        if (pn + strlen(c->path) - (rn == 1 ? 0 : rn) >= FAT32_PATH_MAX) { kernel_directory_close(directory); return -36; }
        moved[k++] = c;
    }
    struct mount* old_view = NULL;
    if (!old_entry) {   /* the root filesystem itself becomes visible at put_old */
        old_view = (void*)arena_alloc(sizeof(*old_view)); if (!old_view) { kernel_directory_close(directory); return -12; }
        memset(old_view, 0, sizeof(*old_view)); old_view->ops = NULL; old_view->subdir[0] = 0; old_view->dev_number = 1;
        strcpy(old_view->type, disk_posix() ? "ext4" : "vfat"); root_source(old_view->source); old_view->owner = ~0U;
        old_view->propagation = ns->root_propagation == 1 ? 0 : ns->root_propagation;
        if ((error = attach_to(ns, old_view, put_old))) { arena_free((uint64_t)old_view, sizeof(*old_view)); kernel_directory_close(directory); return error; }
    }
    for (unsigned i = 0; i < k; i++) {   /* re-append in order so that they cover what new_root's tree has at the same places */
        struct mount* c = moved[i]; unlink_from(ns, c);
        KPATH(path); strcpy(path, put_old);
        const char* tail = c->path + (rn == 1 ? 0 : rn); if (c == old_entry) tail = "";
        if (strcmp(tail, "/")) strcat(path, tail);
        strcpy(c->path, path); c->path_length = strlen(path); basename_of(path, c->root_name);
        if (c == old_entry || (old_view && c->parent == 1)) c->parent = old_entry ? root_entry->id : old_view->id;
        c->next = NULL; struct mount** link = &ns->head; while (*link) link = &(*link)->next; *link = c;
        ns->total++; if (c->virtual_mount) ns->virtual_count++;
    }
    if (old_entry) old_entry->parent = root_entry->id;
    if (old_view) old_view->parent = root_entry->id;
    strcpy(ns->pivoted_from, old_root); ns->pivoted_id = old_entry ? old_entry->id : old_view ? old_view->id : 0;
    root_entry->parent = 1;
    /* every task of this namespace whose root or working directory was the old root */
    KPATH(saved_root); strcpy(saved_root, old_root);
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid))
        for (uint32_t tid = task_next_id(pid, 0); tid; tid = task_next_id(pid, tid)) {
            struct filesystem_state* fs = task_filesystem(tid);
            if (fs && filesystem_mntns(fs) == (ns == &init_mntns ? NULL : ns)) filesystem_pivot(fs, saved_root, directory);
        }
    filesystem_pivot(filesystem_current(), saved_root, directory);
    kernel_directory_close(directory);
    return 0;
}
/* abi3b: Linux change_mnt_propagation. Shared: a new peer group unless it has one (a slave stays a slave too: "shared:N
 * master:M"); slave: of its former peer group when that has other members, else of its old master, else private;
 * private and unbindable leave both. (Mount events do not propagate between peers here: the state and its ids are kept
 * and shown - mountinfo, statmount - as Linux does.) */
static unsigned next_group = 10;
static void propagation_change(struct mount* c, uint8_t value) {
    if (value == 1) { if (c->propagation != 1) c->group = next_group++; c->propagation = 1; }
    else if (value == 2) {
        bool peers = false;
        if (c->propagation == 1) FOR_ALL_MOUNTS(o) if (o != c && !o->detached && o->propagation == 1 && o->group == c->group) peers = true;
        if (c->propagation == 1 && peers) c->master = c->group;
        c->group = 0; c->propagation = c->master ? 2 : 0;
    } else { c->propagation = value; c->group = 0; c->master = 0; }
    c->propagation_shared = c->propagation == 1;
}
static int propagation(const char* target, uint64_t flags) {
    if (!ns_admin()) return -1;
    uint64_t kind = flags & MS_PROPAGATION;
    if (kind & (kind - 1)) return -22;                    /* exactly one type */
    if (flags & ~(MS_PROPAGATION | MS_REC | MS_SILENT)) return -22;
    uint8_t value = kind == MS_SHARED ? 1 : kind == MS_SLAVE ? 2 : kind == MS_UNBINDABLE ? 3 : 0;
    struct mount* m = entry_at(target);
    bool root = !strcmp(target, filesystem_path(filesystem_current(), true)) || !strcmp(target, "/");
    if (!m && !root) {   /* not a mount point */
        { int mount_api_fd_propagation(const char* path, uint64_t kind, bool recursive);   /* mountapi.c (cont3): /proc/self/fd/N of a mount object */
          return mount_api_fd_propagation(target, kind, (flags & MS_REC) != 0); }
    }
    if (root) mntns_now()->root_propagation = value;
    touch_namespace(mntns_now());
    unsigned n = strlen(target);
    for (struct mount* c = mounts; c; c = c->next) {
        if (c->detached) continue;
        bool hit = c == m || ((flags & MS_REC) && (n == 1 || (!strncmp(c->path, target, n) && c->path[n] == '/')));
        if (!hit) continue;
        propagation_change(c, value);
    }
    return 0;
}
int64_t mount_call(struct registers* r) {
    KPATH(target); int error;
    if (r->rax == 166) {                                    /* umount2(target, flags) */
        if ((error = resolve_target(r->rdi, target, !(r->rsi & UMOUNT_NOFOLLOW)))) return error;
        return do_umount(target, (unsigned)r->rsi);
    }
    if (r->rax == 155) {                                    /* pivot_root(new_root, put_old) */
        KPATH(put_old);
        if ((error = resolve_target(r->rdi, target, true)) || (error = resolve_target(r->rsi, put_old, true))) return error;
        reap_detached();
        return pivot_root(target, put_old);
    }
    /* mount(source, target, fstype, flags, data) */
    uint64_t flags = r->r10;
    if ((flags & 0xFFFF0000ULL) == 0xC0ED0000ULL) flags &= 0xFFFF;   /* MS_MGC_VAL */
    KPATH(source); char type[64] = "", data[4096] = "";
    if (r->rdi && (error = copy_user_string(r->rdi, source, FAT32_PATH_MAX))) return error;
    if ((error = resolve_target(r->rsi, target, true))) {
        /* udisks-style user mounts: /media/<user>/<name> may not exist yet, mount_new creates it */
        KPATH(parent);
        if (error != -2 || kernel_user_path(r->rsi, target) || !user_media_target(target, parent)) return error;
    }
    if (r->rdx && (error = copy_user_string(r->rdx, type, sizeof(type)))) return error;
    if (r->r8 && (error = copy_user_string(r->r8, data, sizeof(data)))) return error == -36 ? -22 : error;
    reap_detached();
    if (flags & MS_REMOUNT) return remount(target, flags, data);
    if (flags & MS_BIND) {
        if (mount_proc_exe_source(source)) return -22;
        KPATH(path); strcpy(path, source); struct open_file* bound = NULL;
        if ((error = kernel_path_at((uint64_t)-100, path, true, &bound))) return error;
        return mount_bind(path, target, flags);
    }
    if (flags & MS_MOVE) {
        KPATH(path); strcpy(path, source); struct open_file* bound = NULL;
        if ((error = kernel_path_at((uint64_t)-100, path, true, &bound))) return error;
        return mount_move(path, target);
    }
    if (flags & MS_PROPAGATION) return propagation(target, flags);
    if (!type[0]) return -22;
    return mount_new(source, target, type, flags, data, false);
}
/* statfs on a file of a mount: values = type, bsize, blocks, bfree, bavail, files, ffree, fsid0, fsid1, namemax, frsize, flags */
bool mount_statfs_dev(uint64_t dev, uint64_t values[12]) {
    struct mount* m = NULL;
    FOR_ALL_MOUNTS(c) if (c->dev_number == dev && !c->bound && c->ops && !c->virtual_mount) m = c;
    for (struct mount* c = orphans; c; c = c->next) if (c->dev_number == dev) m = c;
    if (!m) return false;
    if (!readonly(m)) memory_file_writeback(false, 0, ~0ULL);   /* allocations happen at write-back (as the FAT root's statfs) */
    struct mount_statfs s; memset(&s, 0, sizeof(s)); s.block_size = 4096; s.name_max = 255;
    if (!m->dead && m->ops->statfs) m->ops->statfs(m, &s);
    values[0] = s.type; values[1] = s.block_size; values[2] = s.blocks; values[3] = s.free; values[4] = s.available;
    values[5] = s.files; values[6] = s.free_files; values[7] = s.fsid[0] ? s.fsid[0] : (uint32_t)dev; values[8] = s.fsid[1]; values[9] = s.name_max;
    values[10] = s.block_size;
    uint64_t f = 0x20;   /* ST_VALID */
    if (readonly(m)) f |= 1; if (m->flags & MS_NOSUID) f |= 2; if (m->flags & MS_NODEV) f |= 4; if (m->flags & MS_NOEXEC) f |= 8;
    if (m->flags & MS_SYNCHRONOUS) f |= 16; if (m->flags & MS_NOATIME) f |= 1024; if (!(m->flags & (MS_NOATIME | MS_STRICTATIME))) f |= 4096;
    values[11] = f;
    return true;
}
/* abi3b: statfs f_flags of the mount `path` resolves through (Linux calculate_f_flags: that mount's per-mount flags and
 * its superblock's), so a bind mount's ro/nosuid/nodev/noexec/nodiratime/nosymfollow show; false: not on a mount */
bool mount_statfs_flags(const char* path, uint64_t* flags) {
    struct mount* m = mount_find(path, NULL); if (!m || m->virtual_mount) return false;
    struct mount* sb = mount_superblock(m); uint64_t both = m->flags | (sb ? sb->flags & (MS_SYNCHRONOUS | MS_MANDLOCK) : 0);
    uint64_t f = 0x20;   /* ST_VALID */
    if (readonly(m)) f |= 1;
    if (both & MS_NOSUID) f |= 2;
    if (both & MS_NODEV) f |= 4;
    if (both & MS_NOEXEC) f |= 8;
    if (both & MS_SYNCHRONOUS) f |= 16;
    if (both & MS_MANDLOCK) f |= 64;
    if (both & MS_NOATIME) f |= 1024;
    if (both & MS_NODIRATIME) f |= 2048;
    if (!(both & (MS_NOATIME | MS_STRICTATIME))) f |= 4096;   /* ST_RELATIME */
    if (both & MS_NOSYMFOLLOW) f |= 8192;
    *flags = f; return true;
}
/* Block device left (blockdev.c hot-remove path via mount_device_removed): its mounts return EIO from now on. */
void mount_device_removed(struct block_device* dev) {
    FOR_ALL_MOUNTS(m) if (m->part && m->part->dev == dev) m->dead = true;
    for (struct mount* m = orphans; m; m = m->next) if (m->part && m->part->dev == dev) m->dead = true;
}

/* ---- attribute syscalls on mounted files ----
 * kernel.c sends chmod/chown/link/access/statx/fallocate/truncate (and through vfs_call: mknod, utimes) here
 * when the target lies on a mounted filesystem; root files keep vfs.c (ext4) or fsext.c (FAT) semantics. */
#define AT_FDCWD ((uint64_t)-100)
#define AT_NOFOLLOW 0x100ULL
#define AT_EMPTY 0x1000ULL
#define AT_FOLLOW 0x400ULL
struct resolved { char* path; struct open_file* bound; fat32_file_t file; bool disk, mounted; };
static void resolved_done(struct resolved* t) { kpath_free(t->path); }   /* abi3b: path = a PATH_MAX buffer (kpath.c) */
#define RESOLVED(name) struct resolved name __attribute__((cleanup(resolved_done))) = {.path = kpath_alloc()}
static int resolve_at(uint64_t directory, uint64_t address, bool follow, bool empty_ok, struct resolved* t) {
    t->bound = NULL; t->disk = false; t->mounted = false;
    int error;
    if (!address) { if (!empty_ok) return -14; t->path[0] = 0; }
    else if ((error = kernel_user_path(address, t->path))) return error;
    if (!t->path[0]) {
        if (!empty_ok) return -2;
        struct open_file* f = kernel_file(directory); if (!f) return -9;
        fat32_file_t* disk = kernel_file_disk(f);
        t->bound = f;
        if (disk) { t->file = *disk; t->disk = true; t->mounted = disk->mount != 0; if (t->mounted) mnt_refresh_file(&t->file); }
        return 0;
    }
    if ((error = kernel_path_at(directory, t->path, follow, &t->bound))) return error;
    if (t->bound) {
        fat32_file_t* disk = kernel_file_disk(t->bound);
        if (disk) { t->file = *disk; t->disk = true; t->mounted = disk->mount != 0; if (t->mounted) mnt_refresh_file(&t->file); }
        return 0;
    }
    t->mounted = mount_path(t->path);
    if (t->mounted && mnt_lookup(t->path, &t->file)) t->disk = true;
    if (t->disk && !t->file.mount) t->mounted = false;    /* a bind of a root directory */
    return 0;
}
static bool path_argument_on_mount(uint64_t directory, uint64_t address, bool follow, bool empty_ok) {
    RESOLVED(t);
    if (resolve_at(directory, address, follow, empty_ok, &t)) return false;
    if (t.disk) return t.mounted;
    return mount_path(t.path);    /* not existing yet: the parent's filesystem decides (mknod) */
}
/* chown/chmod family on cgroupfs files and directories (cgroup.c: delegation by ownership). */
static bool cgroupfs_target(struct registers* r, char* path) {
    RESOLVED(t); uint64_t dirfd = AT_FDCWD, address = 0, flags = 0; bool fd_only = false;
    switch (r->rax) {
    case 90: case 92: address = r->rdi; break;
    case 94: address = r->rdi; flags = AT_NOFOLLOW; break;
    case 268: dirfd = r->rdi; address = r->rsi; break;
    case 452: dirfd = r->rdi; address = r->rsi; flags = r->r10; break;
    case 260: dirfd = r->rdi; address = r->rsi; flags = r->r8; break;
    case 93: fd_only = true; break;
    default: return false;
    }
    struct open_file* bound = NULL;
    if (fd_only) bound = kernel_file(r->rdi);
    else {
        if (resolve_at(dirfd, address, !(flags & AT_NOFOLLOW), (flags & AT_EMPTY) != 0, &t)) return false;
        bound = t.bound;
        if (!bound) { KPATH_VIEW(view); strcpy(path, mount_virtual_path(t.path, view)); return cgroupfs_path(path); }
    }
    if (!bound || !kernel_file_proc(bound)) return false;
    KPATH_VIEW(view); const char* v = mount_virtual_path(fd_internal_path(bound), view);
    strncpy(path, v, FAT32_PATH_MAX - 1); path[FAT32_PATH_MAX - 1] = 0;
    return cgroupfs_path(path);
}
static bool cgroupfs_attribute(struct registers* r, int64_t* result) {
    KPATH(path);
    if (!cgroupfs_target(r, path)) return false;
    if (r->rax == 90 || r->rax == 268 || r->rax == 452) {
        uint64_t mode = r->rax == 90 ? r->rsi : r->rdx;
        if (r->rax == 452 && (r->r10 & ~(AT_NOFOLLOW | AT_EMPTY))) { *result = -22; return true; }
        *result = cgroupfs_chmod(path, (uint32_t)mode); return true;
    }
    uint64_t uid = r->rax == 260 ? r->rdx : r->rsi, gid = r->rax == 260 ? r->r10 : r->rdx;
    if (r->rax == 260 && (r->r8 & ~(AT_NOFOLLOW | AT_EMPTY))) { *result = -22; return true; }
    uint32_t kuid = ~0U, kgid = ~0U;
    if ((uint32_t)uid != ~0U && !credentials_kernel_from_visible((uint32_t)uid, false, &kuid)) { *result = -22; return true; }
    if ((uint32_t)gid != ~0U && !credentials_kernel_from_visible((uint32_t)gid, true, &kgid)) { *result = -22; return true; }
    *result = cgroupfs_chown(path, kuid, kgid); return true;
}
bool mount_syscall_targets_mount(struct registers* r) {
    { KPATH(path); if (cgroupfs_target(r, path)) return true; }
    if (!mounts) return false;
    switch (r->rax) {
    case 90: case 92: case 132: case 235: case 133: case 76: return path_argument_on_mount(AT_FDCWD, r->rdi, true, false);
    case 94: return path_argument_on_mount(AT_FDCWD, r->rdi, false, false);
    case 93: case 91: case 285: { struct open_file* f = kernel_file(r->rdi); fat32_file_t* d = f ? kernel_file_disk(f) : NULL; return d && d->mount; }
    case 260: return path_argument_on_mount(r->rdi, r->rsi, !(r->r8 & AT_NOFOLLOW), (r->r8 & AT_EMPTY) != 0);
    case 268: case 269: return path_argument_on_mount(r->rdi, r->rsi, true, false);
    case 439: case 452: return path_argument_on_mount(r->rdi, r->rsi, !(r->r10 & AT_NOFOLLOW), (r->r10 & AT_EMPTY) != 0);
    case 332: return path_argument_on_mount(r->rdi, r->rsi, !(r->rdx & AT_NOFOLLOW), (r->rdx & AT_EMPTY) != 0 || !r->rsi);
    case 86: return path_argument_on_mount(AT_FDCWD, r->rdi, false, false) || path_argument_on_mount(AT_FDCWD, r->rsi, false, false);
    case 265: return path_argument_on_mount(r->rdi, r->rsi, (r->r8 & AT_FOLLOW) != 0, (r->r8 & AT_EMPTY) != 0) || path_argument_on_mount(r->rdx, r->r10, false, false);
    case 259: return path_argument_on_mount(r->rdi, r->rsi, false, false);
    case 261: return path_argument_on_mount(r->rdi, r->rsi, true, !r->rsi);
    case 280: return path_argument_on_mount(r->rdi, r->rsi, !(r->r10 & AT_NOFOLLOW), !r->rsi || (r->r10 & AT_EMPTY));
    }
    return false;
}
static int chmod_file(struct resolved* t, uint64_t mode) {
    if (!t->disk) return -2;
    if (t->file.iflags & 0x30U) return -1;   /* abi3b: immutable / append-only (Linux notify_change) */
    struct mount* m = mount_by_id(t->file.mount); if (!m) return -5;
    if (readonly(m)) return -30;
    if (mount_current_uid() != t->file.uid && !capable_on(&t->file, CAP_FOWNER)) return -1;
    if ((t->file.mode & S_IFMT) == S_IFLNK) return -95;
    mode &= 07777;
    if ((mode & S_ISGID) && (t->file.mode & S_IFMT) != S_IFDIR && !credentials_in_group(credentials_current(), t->file.gid, false) && !capable_on(&t->file, CAP_FSETID)) mode &= ~S_ISGID;
    struct mount_attr attr = {.valid = EXT4_ATTR_MODE, .mode = (uint32_t)mode};
    int error = setattr_file(&t->file, &attr); if (error) return error;
    file_refresh_views(&t->file); return 0;
}
int mnt_vfs_fchmod(void* description, uint64_t mode) {
    struct open_file* f = description; fat32_file_t* disk = kernel_file_disk(f);
    if (!disk || !disk->mount) return vfs_fchmod(description, mode);
    RESOLVED(t); t.bound = f; t.disk = true; t.mounted = true; t.file = *disk; mnt_refresh_file(&t.file);
    return chmod_file(&t, mode);
}
static int chown_file(struct resolved* t, uint32_t user_uid, uint32_t user_gid) {
    if (!t->disk) return -2;
    if (t->file.iflags & 0x30U) return -1;   /* abi3b */
    struct mount* m = mount_by_id(t->file.mount); if (!m) return -5;
    uint32_t uid = 0xFFFFFFFFu, gid = 0xFFFFFFFFu;
    if (user_uid != 0xFFFFFFFFu && !credentials_kernel_from_visible(user_uid, false, &uid)) return -22;
    if (user_gid != 0xFFFFFFFFu && !credentials_kernel_from_visible(user_gid, true, &gid)) return -22;
    if (readonly(m)) return -30;
    fat32_file_t* f = &t->file;
    if (uid != 0xFFFFFFFFu && uid != f->uid && !capable_on(f, CAP_CHOWN)) return -1;
    if (gid != 0xFFFFFFFFu && gid != f->gid && !capable_on(f, CAP_CHOWN) && (mount_current_uid() != f->uid || !credentials_in_group(credentials_current(), gid, false))) return -1;
    struct mount_attr attr = {0};
    if (uid != 0xFFFFFFFFu) { attr.valid |= EXT4_ATTR_UID; attr.uid = uid; }
    if (gid != 0xFFFFFFFFu) { attr.valid |= EXT4_ATTR_GID; attr.gid = gid; }
    if (attr.valid && (f->mode & S_IFMT) != S_IFDIR && (f->mode & (S_ISUID | S_ISGID))) {
        unsigned mode = f->mode & ~S_ISUID;
        if ((f->mode & S_ISGID) && (f->mode & 010)) mode &= ~S_ISGID;
        attr.valid |= EXT4_ATTR_MODE; attr.mode = mode & 07777;
    }
    if (!attr.valid) { attr.valid = EXT4_ATTR_CTIME; attr.ctime = (int64_t)native_realtime_ns(); }
    int error = setattr_file(f, &attr); if (error) return error;
    file_refresh_views(f); return 0;
}
#define TIME_NOW (-1LL)
#define TIME_OMIT (-2LL)
static int64_t to_ns(int64_t sec, int64_t ns) {
    const int64_t limit = 9223372035LL;
    if (sec > limit) sec = limit; if (sec < -limit) sec = -limit;
    return sec * 1000000000LL + ns;
}
static int utimes_file(struct resolved* t, int64_t atime, int64_t mtime) {
    if (!t->disk) return -2;
    /* abi3b: Linux vfs_utimes/notify_change - both UTIME_OMIT does nothing; immutable: EPERM; append-only: only "now" for both */
    if (!(atime == TIME_OMIT && mtime == TIME_OMIT) && ((t->file.iflags & 0x10U) || ((t->file.iflags & 0x20U) && !(atime == TIME_NOW && mtime == TIME_NOW)))) return -1;
    if (atime == TIME_OMIT && mtime == TIME_OMIT) return 0;
    struct mount* m = mount_by_id(t->file.mount); if (!m) return -5;
    if (readonly(m)) return -30;
    fat32_file_t* f = &t->file;
    bool explicit = (atime != TIME_NOW && atime != TIME_OMIT) || (mtime != TIME_NOW && mtime != TIME_OMIT);
    if (mount_current_uid() != f->uid && !capable_on(f, CAP_FOWNER)) {
        if (explicit) return -1;
        if (mode_check(m, f, DISK_MAY_WRITE, false)) return -13;
    }
    struct memory_file* cache = f->is_dir ? NULL : memory_file_disk_find(f);
    if (cache) { int error = memory_file_sync(cache, 0, ~0ULL); if (error) return error; mnt_refresh_file(f); }
    int64_t now = (int64_t)native_realtime_ns();
    struct mount_attr attr = {.valid = EXT4_ATTR_CTIME, .ctime = now};
    if (atime != TIME_OMIT) { attr.valid |= EXT4_ATTR_ATIME; attr.atime = atime == TIME_NOW ? now : atime; }
    if (mtime != TIME_OMIT) { attr.valid |= EXT4_ATTR_MTIME; attr.mtime = mtime == TIME_NOW ? now : mtime; }
    int error = setattr_file(f, &attr); if (error) return error;
    if (cache && mtime != TIME_OMIT) cache->changed = (uint64_t)f->mtime;
    file_refresh_views(f); return 0;
}
static int read_times(uint64_t call, uint64_t value, int64_t* times) {
    if (!value) { times[0] = times[1] = TIME_NOW; return 0; }
    if (call == 132) {
        if (!accessible(value, 16, false)) return -14;
        times[0] = to_ns((int64_t)uget64(value), 0); times[1] = to_ns((int64_t)uget64(value + 8), 0); return 0;
    }
    if (!accessible(value, 32, false)) return -14;
    int64_t v[4]; copy_from_user(v, (const void*)value, sizeof(v));
    for (int i = 0; i < 2; i++) {
        int64_t sec = v[2 * i], fraction = v[2 * i + 1];
        if (call == 280) {
            if (fraction == (1LL << 30) - 1) times[i] = TIME_NOW;
            else if (fraction == (1LL << 30) - 2) times[i] = TIME_OMIT;
            else if (fraction < 0 || fraction > 999999999) return -22;
            else times[i] = to_ns(sec, fraction);
        } else {
            if (fraction < 0 || fraction >= 1000000) return -22;
            times[i] = to_ns(sec, fraction * 1000);
        }
    }
    return 0;
}
static int link_paths(uint64_t olddir, uint64_t oldaddr, uint64_t newdir, uint64_t newaddr, uint64_t flags) {
    if (flags & ~(AT_FOLLOW | AT_EMPTY)) return -22;
    if ((flags & AT_EMPTY) && !capable(CAP_DAC_READ_SEARCH)) return -2;
    RESOLVED(source);
    int error = resolve_at(olddir, oldaddr, (flags & AT_FOLLOW) != 0, (flags & AT_EMPTY) != 0, &source); if (error) return error;
    KPATH(path); struct open_file* bound;
    if ((error = kernel_user_path(newaddr, path))) return error;
    if (!path[0]) return -2;
    if ((error = kernel_path_at(newdir, path, false, &bound))) return error;
    fat32_file_t existing;
    if (bound || mnt_lookup(path, &existing)) return -17;
    if (!source.disk) return -2;
    TARGET(a); TARGET(b); bool am = translate(source.path[0] ? source.path : path, &a), bm = translate(path, &b);
    if (!source.file.mount || !bm || !b.fs || b.fs->id != source.file.mount || (am && a.fs != b.fs)) return -18;
    if (source.file.is_dir) return -1;
    if ((error = mnt_parent_access(path))) return error;
    struct mount* m = b.fs;
    if (!m->ops->link) return -1;                         /* vfat, exfat: no hard links (EPERM) */
    if ((error = m->ops->link(m, &source.file, b.rest))) return error;
    mnt_refresh_file(&source.file); file_refresh_views(&source.file);
    return 0;
}
static int mknod_path(uint64_t directory, uint64_t address, uint64_t mode, uint64_t dev) {
    uint32_t type = (uint32_t)mode & S_IFMT;
    if (!type) type = S_IFREG;
    if (type != S_IFREG && type != S_IFCHR && type != S_IFBLK && type != S_IFIFO && type != S_IFSOCK) return -22;
    if ((type == S_IFCHR || type == S_IFBLK) && !(type == S_IFCHR && dev == 0) && !capable(CAP_MKNOD)) return -1;   /* whiteouts (0:0) need no capability (Linux 5.8) */
    if ((type == S_IFCHR || type == S_IFBLK) && !(type == S_IFCHR && dev == 0)) {   /* the cgroup device controller (bpf.c): mknod access */
        int bpf_device_access(unsigned type, uint32_t major, uint32_t minor, unsigned access);
        uint32_t major = (uint32_t)((dev >> 8) & 0xFFF) | (uint32_t)((dev >> 32) & ~0xFFFULL), minor = (uint32_t)((dev & 0xFF) | ((dev >> 12) & 0xFFFFFF00ULL));
        if (bpf_device_access(type == S_IFBLK ? 1 : 2, major, minor, 1)) return -1;
    }
    KPATH(path); int error = kernel_user_path(address, path); if (error) return error;
    if (!path[0]) return -2;
    struct open_file* bound;
    if ((error = kernel_path_at(directory, path, false, &bound))) return error;
    fat32_file_t file;
    if (bound || mnt_lookup(path, &file)) return -17;
    if ((error = mnt_parent_access(path))) return error;
    return mnt_create_node(path, type | ((uint32_t)mode & 07777), (uint32_t)dev, NULL, &file);
}
int64_t fsext_call(struct registers* registers);
int64_t mnt_vfs_call(struct registers* r) {
    { int64_t result; if (cgroupfs_attribute(r, &result)) return result; }
    if (!mount_syscall_targets_mount(r)) return vfs_call(r);
    RESOLVED(t); int error; int64_t times[2];
    switch (r->rax) {
    case 76: return vfs_call(r);       /* generic: truncate through an open description and the page cache */
    case 332: return fsext_call(r);    /* generic statx from stat */
    case 90: case 268: case 452: {
        uint64_t dirfd = r->rax == 90 ? AT_FDCWD : r->rdi, path = r->rax == 90 ? r->rdi : r->rsi, mode = r->rax == 90 ? r->rsi : r->rdx;
        uint64_t flags = r->rax == 452 ? r->r10 : 0;
        if (flags & ~(AT_NOFOLLOW | AT_EMPTY)) return -22;
        if ((error = resolve_at(dirfd, path, !(flags & AT_NOFOLLOW), (flags & AT_EMPTY) != 0, &t))) return error;
        return chmod_file(&t, mode);
    }
    case 91: { struct open_file* f = kernel_file(r->rdi); return f ? mnt_vfs_fchmod(f, r->rsi) : -9; }
    case 92: case 94: case 260: {
        uint64_t dirfd = r->rax == 260 ? r->rdi : AT_FDCWD, path = r->rax == 260 ? r->rsi : r->rdi;
        uint64_t uid = r->rax == 260 ? r->rdx : r->rsi, gid = r->rax == 260 ? r->r10 : r->rdx;
        uint64_t flags = r->rax == 260 ? r->r8 : r->rax == 94 ? AT_NOFOLLOW : 0;
        if (flags & ~(AT_NOFOLLOW | AT_EMPTY)) return -22;
        if ((error = resolve_at(dirfd, path, !(flags & AT_NOFOLLOW), (flags & AT_EMPTY) != 0, &t))) return error;
        return chown_file(&t, (uint32_t)uid, (uint32_t)gid);
    }
    case 93: {
        struct open_file* f = kernel_file(r->rdi); if (!f) return -9;
        fat32_file_t* disk = kernel_file_disk(f); if (!disk) return -1;
        t.bound = f; t.disk = true; t.file = *disk; mnt_refresh_file(&t.file);
        return chown_file(&t, (uint32_t)r->rsi, (uint32_t)r->rdx);
    }
    case 86: return link_paths(AT_FDCWD, r->rdi, AT_FDCWD, r->rsi, 0);
    case 265: return link_paths(r->rdi, r->rsi, r->rdx, r->r10, r->r8);
    case 133: return mknod_path(AT_FDCWD, r->rdi, r->rsi, r->rdx);
    case 259: return mknod_path(r->rdi, r->rsi, r->rdx, r->r10);
    case 132: case 235: case 261: case 280: {
        uint64_t dirfd = r->rax == 261 || r->rax == 280 ? r->rdi : AT_FDCWD, path = r->rax == 261 || r->rax == 280 ? r->rsi : r->rdi;
        uint64_t value = r->rax == 261 || r->rax == 280 ? r->rdx : r->rsi, flags = r->rax == 280 ? r->r10 : 0;
        if (flags & ~(AT_NOFOLLOW | AT_EMPTY)) return -22;
        if (!path && (int32_t)dirfd == -100) return -14;   /* abi3b: Linux do_utimes - no name with AT_FDCWD: EFAULT */
        if ((error = read_times(r->rax, value, times))) return error;
        if ((error = resolve_at(dirfd, path, !(flags & AT_NOFOLLOW), !path || (flags & AT_EMPTY), &t))) return error;
        return utimes_file(&t, times[0], times[1]);
    }
    case 269: case 439: {
        uint64_t mode = r->rdx, flags = r->rax == 439 ? r->r10 : 0;
        if (mode & ~7ULL) return -22;
        if (flags & ~(AT_NOFOLLOW | 0x200ULL | AT_EMPTY)) return -22;
        if ((error = resolve_at(r->rdi, r->rsi, !(flags & AT_NOFOLLOW), (flags & AT_EMPTY) != 0, &t))) return error;
        if (!t.disk) return -2;
        unsigned mask = (mode & 4 ? DISK_MAY_READ : 0) | (mode & 2 ? DISK_MAY_WRITE : 0) | (mode & 1 ? DISK_MAY_EXEC : 0);
        return mnt_access(&t.file, mask, (flags & 0x200) != 0);
    }
    case 285: {
        struct open_file* f = kernel_file(r->rdi); if (!f) return -9;
        fat32_file_t* disk = kernel_file_disk(f); if (!disk) return -19;
        if ((int64_t)r->rdx < 0 || (int64_t)r->r10 <= 0) return -22;
        if (disk->is_dir) return -21;
        struct mount* m = mount_by_id(disk->mount); if (!m) return -5;
        if (readonly(m)) return -30;
        if (!m->ops->fallocate) return -95;
        struct memory_file* cache = kernel_file_memory(f);
        bool own = cache && cache->disk.mount == disk->mount;   /* an overlay file: the cache is its real file's */
        if (cache) { int e = memory_file_sync(cache, 0, ~0ULL); if (e) return e; if (own) *disk = cache->disk; }
        int e = m->ops->fallocate(m, disk, (unsigned)r->rsi, r->rdx, r->r10); disk->mount = m->id;
        if (e) return e;
        if (cache) { if (own) cache->disk = *disk; if (disk->size > cache->size) { cache->size = disk->size; cache->valid_size = disk->size; } }
        file_refresh_views(disk); return 0;
    }
    }
    return vfs_call(r);
}

/* ---- /proc/mounts, /proc/self/mountinfo ---- */
static unsigned add(char* out, unsigned used, unsigned capacity, const char* text) {
    unsigned n = strlen(text);
    if (used + n >= capacity) return used;
    memcpy(out + used, text, n + 1); return used + n;
}
static void escape(const char* in, char* out, unsigned capacity) {   /* spaces, tabs, newlines and backslashes as octal (seq_file mangle) */
    unsigned n = 0;
    for (; *in && n + 5 < capacity; in++) {
        if (*in == ' ' || *in == '\t' || *in == '\n' || *in == '\\') { out[n++] = '\\'; out[n++] = (char)('0' + ((*in >> 6) & 7)); out[n++] = (char)('0' + ((*in >> 3) & 7)); out[n++] = (char)('0' + (*in & 7)); }
        else out[n++] = *in;
    }
    out[n] = 0;
}
const struct block_partition* ext4_dev_partition(void);
const char* dm_device_name(const struct block_device* dev);
static void root_source(char* out) {
    const struct block_partition* p = disk_posix() ? ext4_dev_partition() : block_root();
    const char* mapped = p ? dm_device_name(p->dev) : NULL;   /* a LUKS root (cryptroot.c): /dev/mapper/NAME, as Linux shows it */
    if (mapped && strlen(mapped) < 48) { strcpy(out, "/dev/mapper/"); strcat(out, mapped); return; }
    if (p) { strcpy(out, "/dev/"); strcat(out, p->linux_name); return; }   /* the FAT or ext4 root volume (an md root: /dev/mdN) */
    for (unsigned i = 0; i < block_partition_count(); i++) {   /* ext4 root: the listed partition the driver holds */
        const struct block_partition* q = block_partition_get(i);
        if (q && q->holders && q->number) { strcpy(out, "/dev/"); strcat(out, q->linux_name); return; }
    }
    strcpy(out, "/dev/root");
}
/* The caller's view (Linux show_mountinfo with seq_path_root): its mount namespace's entries, mount points relative to
 * its root directory, entries outside that root left out. The root filesystem and the kernel's own proc/sys/dev mounts
 * belong to the initial tree: they are listed while the caller's root is "/" (a pivot_root'ed container has its own). */
static unsigned entry_id(const struct mount* m) {   /* initial-namespace superblocks: 20 + st_dev (statx/name_to_handle_at) */
    return mntns_now() == &init_mntns && !m->bound && !m->virtual_mount && m->ops ? (unsigned)(20 + m->dev_number) : 1000 + m->id;
}
static const char* view_root(const struct mount* m, char* out) {   /* mountinfo field 4: the mount's root inside its filesystem */
    if (!m->virtual_mount) { strcpy(out, "/"); if (m->subdir[0]) strcat(out, m->subdir); return out; }
    const char* base = !strncmp(m->subdir, "/sys/fs/cgroup", 14) ? "/sys/fs/cgroup" : !strncmp(m->subdir, "/proc", 5) ? "/proc" :
                       !strncmp(m->subdir, "/dev/pts", 8) ? "/dev/pts" : !strncmp(m->subdir, "/sys", 4) ? "/sys" : "/dev";
    const char* rest = m->subdir + strlen(base);
    strcpy(out, *rest ? rest : "/"); return out;
}
#define ESCAPED_PATH (FAT32_PATH_MAX + 512)   /* abi3b: a PATH_MAX mount point, escaped (longer escapes are cut) */
unsigned mount_proc_text(char* out, unsigned capacity, bool info) {
    unsigned used = 0; out[0] = 0;
    char* work = kalloc(4 * ESCAPED_PATH + FAT32_PATH_MAX + 1310); if (!work) return 0;   /* abi3b: off the stack */
    char *line = work, *point = line + 2 * ESCAPED_PATH + 1300, *sub = point + ESCAPED_PATH, *rootpath = sub + ESCAPED_PATH;
    char root[64], number[24];
    const char* reader_root = filesystem_path(filesystem_current(), true); unsigned rl = strlen(reader_root);
    bool host_root = rl == 1;
    root_source(root);
    const char* root_type = disk_posix() ? "ext4" : "vfat";
    const char* root_rw = disk_is_readonly() ? "ro" : "rw";
    if (host_root && !info && mntns_now() == &init_mntns) {
        strcpy(line, root); strcat(line, " / "); strcat(line, root_type); strcat(line, " "); strcat(line, root_rw);
        strcat(line, disk_posix() ? ",relatime 0 0\n" : ",relatime,fmask=0077,dmask=0077,codepage=437,iocharset=utf8 0 0\n");
        used = add(out, used, capacity, line);
        used = add(out, used, capacity, "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
                                        "sysfs /sys sysfs rw,nosuid,nodev,noexec,relatime 0 0\n"
                                        "devtmpfs /dev devtmpfs rw,nosuid 0 0\n"
                                        "devpts /dev/pts devpts rw,nosuid,noexec,relatime,gid=5,mode=620,ptmxmode=666 0 0\n"
                                        "tmpfs /dev/shm tmpfs rw,nosuid,nodev 0 0\n"
                                        "cgroup2 /sys/fs/cgroup cgroup2 rw,nosuid,nodev,noexec,relatime,nsdelegate 0 0\n");
    } else if (host_root && mntns_now() != &init_mntns) {   /* a copied namespace: its own entries carry /proc, /sys, /dev */
        strcpy(line, root); strcat(line, " / "); strcat(line, root_type); strcat(line, " "); strcat(line, root_rw);
        strcat(line, disk_posix() ? ",relatime 0 0\n" : ",relatime,fmask=0077,dmask=0077,codepage=437,iocharset=utf8 0 0\n");
        if (!info) used = add(out, used, capacity, line);
    }
    if (host_root && info && mntns_now() != &init_mntns) {
        uint8_t rp = mntns_now()->root_propagation; const char* shared = rp == 1 ? " shared:1" : rp == 2 ? " master:1" : rp == 3 ? " unbindable" : "";
        strcpy(line, "21 1 0:1 / / "); strcat(line, root_rw); strcat(line, ",relatime"); strcat(line, shared); strcat(line, " - "); strcat(line, root_type); strcat(line, " ");
        strcat(line, root); strcat(line, " "); strcat(line, root_rw); strcat(line, disk_posix() ? "\n" : ",fmask=0077,dmask=0077\n");
        used = add(out, used, capacity, line);
    } else if (host_root && info) {
        uint8_t rp = mntns_now()->root_propagation; const char* shared = rp == 1 ? " shared:1" : rp == 2 ? " master:1" : rp == 3 ? " unbindable" : "";
        strcpy(line, "21 1 0:1 / / "); strcat(line, root_rw); strcat(line, ",relatime"); strcat(line, shared); strcat(line, " - "); strcat(line, root_type); strcat(line, " ");
        strcat(line, root); strcat(line, " "); strcat(line, root_rw); strcat(line, disk_posix() ? "\n" : ",fmask=0077,dmask=0077\n");
        used = add(out, used, capacity, line);
        used = add(out, used, capacity, "27 21 0:7 / /proc rw,nosuid,nodev,noexec,relatime shared:2 - proc proc rw\n"
                                        "32 21 0:12 / /sys rw,nosuid,nodev,noexec,relatime shared:6 - sysfs sysfs rw\n"
                                        "29 21 0:9 / /dev rw,nosuid shared:3 - devtmpfs devtmpfs rw\n"
                                        "31 29 0:11 / /dev/pts rw,nosuid,noexec,relatime shared:4 - devpts devpts rw,gid=5,mode=620,ptmxmode=666\n"
                                        "30 29 0:10 / /dev/shm rw,nosuid,nodev shared:5 - tmpfs tmpfs rw\n"
                                        "33 32 0:13 / /sys/fs/cgroup rw,nosuid,nodev,noexec,relatime shared:7 - cgroup2 cgroup2 rw,nsdelegate\n");
    }
    for (struct mount* m = mounts; m; m = m->next) {
        if (m->detached) continue;
        const char* shown = m->path;
        if (!host_root) {
            if (strncmp(m->path, reader_root, rl) || (m->path[rl] && m->path[rl] != '/')) continue;   /* outside the caller's root */
            shown = m->path[rl] ? m->path + rl : "/";
        }
        char source[400], per[160], super[300];
        escape(shown, point, ESCAPED_PATH); escape(m->source, source, sizeof(source));
        options_text(m, per, sizeof(per), false); options_text(mount_superblock(m), super, sizeof(super), true);
        line[0] = 0;
        if (!info) {
            strcat(line, source); strcat(line, " "); strcat(line, point); strcat(line, " "); strcat(line, m->type); strcat(line, " ");
            /* /proc/mounts: per-mount and superblock options in one list */
            strcat(line, per); const char* o = mount_superblock(m)->options; if (o[0]) { strcat(line, ","); strcat(line, o); } strcat(line, " 0 0\n");
        } else {
            struct mount* parent = NULL; for (struct mount* p = mounts; p; p = p->next) if (p->id == m->parent && p != m) parent = p;
            number64(entry_id(m), number); strcat(line, number); strcat(line, " ");
            number64(parent ? entry_id(parent) : host_root ? 21 : entry_id(m), number); strcat(line, number); strcat(line, " ");
            uint64_t dev = m->dev_number; uint32_t major = (uint32_t)(((dev >> 8) & 0xFFF) | ((dev >> 32) & ~0xFFFULL)), minor = (uint32_t)((dev & 0xFF) | ((dev >> 12) & ~0xFFULL));
            number64(major, number); strcat(line, number); strcat(line, ":"); number64(minor, number); strcat(line, number);
            escape(view_root(m, rootpath), sub, ESCAPED_PATH); strcat(line, " "); strcat(line, sub);
            strcat(line, " "); strcat(line, point); strcat(line, " "); strcat(line, per);
            if (m->propagation == 1) { strcat(line, " shared:"); number64(m->group ? m->group : m->id, number); strcat(line, number); }
            if ((m->propagation == 1 || m->propagation == 2) && m->master) { strcat(line, " master:"); number64(m->master, number); strcat(line, number); }   /* abi3b: the real master group */
            else if (m->propagation == 2) strcat(line, " master:1");
            else if (m->propagation == 3) strcat(line, " unbindable");
            strcat(line, " - "); strcat(line, m->type);
            strcat(line, " "); strcat(line, source); strcat(line, " "); strcat(line, super); strcat(line, "\n");
        }
        used = add(out, used, capacity, line);
    }
    kfree(work, 4 * ESCAPED_PATH + FAT32_PATH_MAX + 1310);
    return used;
}
/* ---- /etc/fstab at boot ----
 * fs_spec (device path, UUID=, LABEL=, PARTUUID=, PARTLABEL=) fs_file fs_vfstype fs_mntops; "noauto", swap and the
 * root ("/") are skipped; options defaults/rw/ro/nosuid/nodev/noexec/sync/noatime/relatime/user/users/nofail, the
 * rest go to the filesystem. FUSE types need their userspace daemon and are left to the session. */
static uint64_t flag_option(const char* key, bool* consumed) {
    static const struct { const char* name; uint64_t set, clear; } table[] = {
        {"defaults", 0, 0}, {"rw", 0, MS_RDONLY}, {"ro", MS_RDONLY, 0}, {"nosuid", MS_NOSUID, 0}, {"suid", 0, MS_NOSUID},
        {"nodev", MS_NODEV, 0}, {"dev", 0, MS_NODEV}, {"noexec", MS_NOEXEC, 0}, {"exec", 0, MS_NOEXEC}, {"sync", MS_SYNCHRONOUS, 0},
        {"async", 0, MS_SYNCHRONOUS}, {"noatime", MS_NOATIME, 0}, {"relatime", MS_RELATIME, 0}, {"strictatime", MS_STRICTATIME, 0},
        {"nodiratime", MS_NODIRATIME, 0}, {"dirsync", MS_DIRSYNC, 0}, {"auto", 0, 0}, {"nofail", 0, 0}, {"user", MS_NOSUID | MS_NODEV | MS_NOEXEC, 0},
        {"users", MS_NOSUID | MS_NODEV | MS_NOEXEC, 0}, {"nouser", 0, 0}, {"lazytime", MS_LAZYTIME, 0}, {"x-systemd.automount", 0, 0}};
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) if (!strcmp(key, table[i].name)) { *consumed = true; return table[i].set | (table[i].clear << 32); }
    *consumed = !strncmp(key, "x-", 2) || !strncmp(key, "comment=", 8);
    return 0;
}
void mount_fstab(void) {
    fat32_file_t f;
    if (!mnt_lookup("/etc/fstab", &f) || f.is_dir || !f.size || f.size > 65536) return;
    char* text = (void*)arena_alloc(f.size + 1); if (!text) return;
    if (mnt_read_file(&f, 0, f.size, text) != (int32_t)f.size) { arena_free((uint64_t)text, f.size + 1); return; }
    text[f.size] = 0;
    for (char* line = text; line && *line;) {
        char* end = s_strchr(line, '\n'); if (end) *end = 0;
        char* fields[6] = {0}; unsigned n = 0; char* p = line;
        while (*p && n < 6) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p || *p == '#') break;
            fields[n++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = 0;
        }
        line = end ? end + 1 : NULL;
        if (n < 3 || !strcmp(fields[1], "/") || !strcmp(fields[2], "swap") || !strcmp(fields[1], "none")) continue;
        char options[256] = "", raw[256]; strncpy(raw, n > 3 ? fields[3] : "defaults", sizeof(raw) - 1); raw[sizeof(raw) - 1] = 0;
        uint64_t flags = 0; bool noauto = false, nofail = false;
        char* cursor = raw; char key[64], value[160];
        while (mount_option(&cursor, key, sizeof(key), value, sizeof(value))) {
            if (!strcmp(key, "noauto")) { noauto = true; continue; }
            if (!strcmp(key, "nofail")) nofail = true;
            bool consumed; uint64_t bits = flag_option(key, &consumed);
            if (consumed) { flags = (flags | (bits & 0xFFFFFFFFULL)) & ~(bits >> 32); continue; }
            if (strlen(options) + strlen(key) + strlen(value) + 3 < sizeof(options)) { if (options[0]) strcat(options, ","); strcat(options, key); if (value[0]) { strcat(options, "="); strcat(options, value); } }
        }
        if (noauto || !strncmp(fields[2], "fuse", 4)) continue;
        KPATH(device);
        if (!strncmp(fields[0], "UUID=", 5) || !strncmp(fields[0], "LABEL=", 6) || !strncmp(fields[0], "PARTUUID=", 9) || !strncmp(fields[0], "PARTLABEL=", 10)) {
            if (fsprobe_resolve(fields[0], device, FAT32_PATH_MAX)) { if (!nofail) { vga_print("[64] FSTAB no device for "); vga_print(fields[0]); vga_print("\n"); } continue; }
        } else strncpy(device, fields[0], FAT32_PATH_MAX - 1), device[FAT32_PATH_MAX - 1] = 0;
        int error;
        bool bind = false; { char* c = raw; while (mount_option(&c, key, sizeof(key), value, sizeof(value))) if (!strcmp(key, "bind")) bind = true; }
        if (bind) error = mount_bind(device, fields[1], flags);
        else error = mount_new(device, fields[1], fields[2], flags, options, true);
        if (error) { vga_print("[64] FSTAB mount failed: "); vga_print(fields[1]); char e[24]; number64((uint64_t)-error, e); vga_print(" errno="); vga_print(e); vga_print("\n"); }
    }
    arena_free((uint64_t)text, f.size + 1);
}
__attribute__((weak)) int fsprobe_resolve(const char* spec, char* device, unsigned capacity) { (void)spec; (void)device; (void)capacity; return -2; }
/* ---- mountapi.c: fsopen/fsconfig/fsmount/move_mount/open_tree/fspick/mount_setattr do the same operations ---- */
bool mount_path_readonly(const char* path) { struct mount* m = mount_find(path, NULL); return m && readonly(m); }   /* kernel.c */
bool mount_type_known(const char* type) {
    if (virtual_root(type) || !strcmp(type, "cgroup2") || !strcmp(type, "mqueue")) return true;
    const struct mount_ops* ops = type_named(type); return ops && ops->mount;
}
int mount_api_new(const char* source, const char* target, const char* type, uint64_t flags, char* data) { reap_detached(); return mount_new(source, target, type, flags, data, false); }
int mount_api_bind(const char* source, const char* target, uint64_t flags) { reap_detached(); return mount_bind(source, target, flags); }
int mount_api_move(const char* source, const char* target) { reap_detached(); return mount_move(source, target); }
/* abi3b: move_mount(MOVE_MOUNT_BENEATH) of a cloned tree (Linux 6.5): the new entry goes just below the topmost mount at
 * target - that one stays what the path shows, the new one shows once it is unmounted (LTP move_mount03). Lookups take
 * the last of equally long matches (find_in), so below = before it in the namespace's list. */
int mount_api_bind_beneath(const char* source, const char* target, uint64_t flags) {
    reap_detached();
    struct mount* top = entry_at(target); if (!top) return -22;   /* only beneath a mount */
    if (!strcmp(target, "/")) return -22;
    int error = mount_bind(source, target, flags); if (error) return error;
    struct mount* fresh = entry_at(target); if (!fresh || fresh == top) return 0;
    struct mnt_namespace* ns = mntns_now();
    for (struct mount** link = &ns->head; *link; link = &(*link)->next) if (*link == fresh) { *link = fresh->next; break; }
    for (struct mount** link = &ns->head; *link; link = &(*link)->next) if (*link == top) { fresh->next = top; *link = fresh; break; }
    fresh->parent = top->parent; top->parent = fresh->id;
    touch_namespace(ns);
    return 0;
}
int mount_api_remount(const char* target, uint64_t flags, char* data) { reap_detached(); return remount(target, flags, data); }
/* the mount whose root `path` is: 1 (*flags, *type), 0 the root filesystem ("/"), -EINVAL not a mount root */
int mount_api_root(const char* path, uint64_t* flags, char* type, unsigned capacity) {
    struct mount* m = NULL;
    for (struct mount* c = mounts; c; c = c->next) if (!c->detached && !strcmp(c->path, path)) m = c;
    if (m) { *flags = m->flags | (m->propagation_shared ? MS_SHARED : 0); strncpy(type, m->type, capacity - 1); type[capacity - 1] = 0; return 1; }
    if (strcmp(path, "/")) return -22;
    *flags = disk_is_readonly() ? MS_RDONLY : 0; strncpy(type, disk_posix() ? "ext4" : "vfat", capacity - 1); type[capacity - 1] = 0; return 0;
}
/* mount_setattr's propagation (MS_SHARED/SLAVE/PRIVATE/UNBINDABLE, AT_RECURSIVE: the whole subtree), as mount(2) */
int mount_api_propagation(const char* path, uint64_t kind, bool recursive) { return propagation(path, kind | (recursive ? MS_REC : 0)); }
/* Linux may_mount(): CAP_SYS_ADMIN over the user namespace that owns the caller's mount namespace (the new mount API) */
bool mount_may_mount(void) { return ns_admin(); }
/* ---- mount namespaces: lifetime, copies (CLONE_NEWNS), setns, /proc/PID/ns/mnt ---- */
struct mnt_namespace* mntns_get(struct mnt_namespace* ns) { if (!ns) ns = &init_mntns; ns->references++; return ns; }
void mntns_put(struct mnt_namespace* ns) {
    if (!ns) return;
    if (!ns->references) panic("mount namespace reference underflow");
    if (--ns->references || ns == &init_mntns) return;
    for (;;) {   /* newest first: children before their parents */
        struct mount* last = NULL;
        for (struct mount* m = ns->head; m; m = m->next) last = m;
        if (!last) break;
        unmount_from(ns, last, false);
    }
    for (struct mnt_namespace** link = &all_namespaces; *link; link = &(*link)->next_ns) if (*link == ns) { *link = ns->next_ns; break; }
    if (ns->owner) namespace_release(ns->owner);
    kfree(ns, sizeof(*ns));
}
uint64_t mntns_inode(struct mnt_namespace* ns) { return (ns ? ns : &init_mntns)->inode; }
/* A copy of `from`: every entry in order (superblocks shared, parents renumbered). Linux lock_mnt_tree: when the new
 * namespace belongs to another user namespace than the old one, every copied mount is locked (MNT_LOCKED) with its
 * ro/nosuid/nodev/noexec flags (MNT_LOCK_*), so a less privileged owner cannot unmount, move or loosen what covers
 * something the old owner's mounts hide. */
struct mnt_namespace* mntns_copy(struct mnt_namespace* from, struct user_namespace* owner, int* error) {
    if (!from) from = &init_mntns;
    struct mnt_namespace* ns = kalloc(sizeof(*ns)); if (!ns) { *error = -12; return NULL; }
    memset(ns, 0, sizeof(*ns)); ns->references = 1; ns->inode = next_mntns_inode++; ns->root_propagation = from->root_propagation;
    if (owner && namespace_id(owner) == 0) owner = NULL;   /* the initial user namespace */
    ns->owner = owner; if (owner) namespace_retain(owner);
    bool lock = owner != from->owner;
    unsigned old_ids[MAX_MOUNTS], new_ids[MAX_MOUNTS], k = 0;
    if (from == &init_mntns) {   /* the kernel's own /proc, /sys, /dev views become ordinary (movable, lockable) entries */
        static const char* const views[][3] = {{"/proc", "proc", "proc"}, {"/sys", "sysfs", "sysfs"}, {"/sys/fs/cgroup", "cgroup2", "cgroup2"},
                                               {"/dev", "devtmpfs", "devtmpfs"}, {"/dev/pts", "devpts", "devpts"}, {"/dev/shm", "tmpfs", "tmpfs"}};
        static const uint64_t view_flags[] = {MS_NOSUID | MS_NODEV | MS_NOEXEC, MS_NOSUID | MS_NODEV | MS_NOEXEC, MS_NOSUID | MS_NODEV | MS_NOEXEC, MS_NOSUID, MS_NOSUID | MS_NOEXEC, MS_NOSUID | MS_NODEV};
        static const unsigned view_dev[] = {7, 12, CGROUP_DEV, 9, 11, 10};
        for (unsigned i = 0; i < 6; i++) {
            struct mount* v = (void*)arena_alloc(sizeof(*v)); if (!v) { *error = -12; mntns_put(ns); return NULL; }
            memset(v, 0, sizeof(*v)); v->ops = &virtual_ops; v->virtual_mount = true; strcpy(v->subdir, views[i][0]);
            strcpy(v->type, views[i][1]); strcpy(v->source, views[i][2]); v->flags = view_flags[i]; v->dev_number = view_dev[i]; v->owner = ~0U;
            v->propagation = from->root_propagation == 1 ? 1 : 0; v->group = 2 + i;
            if (lock) { v->locked = true; v->lock_flags = v->flags & LOCKABLE; }
            if (attach_to(ns, v, views[i][0])) { arena_free((uint64_t)v, sizeof(*v)); *error = -12; mntns_put(ns); return NULL; }
        }
    }
    for (struct mount* m = from->head; m; m = m->next) {
        if (m->detached) continue;
        struct mount* c = clone_entry(m);
        if (!c || k == MAX_MOUNTS) { if (c) { if (c->bound) sb_put(c->bound, false); entry_free(c); } *error = -12; mntns_put(ns); return NULL; }
        if (lock) { c->locked = true; c->lock_flags = m->flags & LOCKABLE; }
        c->owner = m->owner;
        unsigned parent = m->parent;
        if (attach_to(ns, c, m->path)) { if (c->bound) sb_put(c->bound, false); entry_free(c); *error = -12; mntns_put(ns); return NULL; }
        old_ids[k] = m->id; new_ids[k] = c->id; k++;
        c->parent = parent;   /* renumbered below */
    }
    for (struct mount* c = ns->head; c; c = c->next) {
        unsigned mapped = 1;
        for (unsigned i = 0; i < k; i++) if (old_ids[i] == c->parent) mapped = new_ids[i];
        c->parent = mapped;
    }
    ns->next_ns = all_namespaces; all_namespaces = ns;
    *error = 0; return ns;
}
/* setns(CLONE_NEWNS) (Linux mntns_install): CAP_SYS_ADMIN over the target's owner, CAP_SYS_CHROOT and CAP_SYS_ADMIN in
 * the caller's own namespace, an unshared fs_struct; root and working directory become the namespace's root. */
bool filesystem_pivot(struct filesystem_state* state, const char* old_root, struct open_file* new_root);
int filesystem_set_root(struct filesystem_state* state, struct open_file* directory, bool root);
int mntns_setns(struct mnt_namespace* target) {
    struct credentials* c = credentials_current();
    if (!credentials_capable(c, target->owner, CAP_SYS_ADMIN) || !credentials_capable(c, credentials_namespace(c), 18) ||
        !credentials_capable(c, credentials_namespace(c), CAP_SYS_ADMIN)) return -1;
    struct filesystem_state* fs = filesystem_current();
    if (filesystem_users(fs) != 1) return -22;
    if (target == mntns_now()) return 0;
    /* the namespace's root: what its tasks see as "/" (its first task's root), else "/" */
    KPATH(root); strcpy(root, "/");
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid)) {
        uint32_t tid = task_next_id(pid, 0); struct filesystem_state* other = tid ? task_filesystem(tid) : NULL;
        if (other && filesystem_mntns(other) == (target == &init_mntns ? NULL : target)) { strcpy(root, filesystem_path(other, true)); break; }
    }
    filesystem_set_mntns(fs, target == &init_mntns ? NULL : mntns_get(target));
    int error; struct open_file* directory = kernel_directory_open(root, &error);
    if (!directory) { directory = kernel_directory_open("/", &error); if (!directory) return 0; }
    filesystem_set_root(fs, strcmp(root, "/") ? directory : NULL, true); filesystem_set_root(fs, directory, false);
    kernel_directory_close(directory);
    return 0;
}
/* ---- the proc/sys/dev views: a path inside a virtual mount, as the kernel path it shows (proc.c, device.c, kernel.c
 * ask before their own tables) ---- */
bool mount_virtual_active(void) { return mntns_now()->virtual_count != 0; }   /* abi3b: KPATH_VIEW (native.h) */
const char* mount_virtual_path(const char* path, char* buffer) {
    struct mnt_namespace* ns = mntns_now();
    if (!ns->virtual_count || !path || path[0] != '/' || !buffer) return path;
    const char* rest = NULL; struct mount* m = mount_find(path, &rest);
    if (!m || !m->virtual_mount) return path;
    unsigned a = strlen(m->subdir), b = strlen(rest);
    if (a + 1 + b >= FAT32_PATH_MAX) return path;
    strcpy(buffer, m->subdir);
    if (b) { if (strcmp(buffer, "/")) strcat(buffer, "/"); strcat(buffer, rest); }
    return buffer;
}
/* abi3b: statx STATX_MNT_ID(_UNIQUE) and fdinfo mnt_id - the mountinfo id of the mount `path` resolves through (a bind
 * mount has its own), else 20 + st_dev as before (the root filesystem: 21) */
/* abi3b: a mountinfo id of the caller's mount namespace, reachable from its root or not (statmount/listmount: EPERM for
 * a mount outside a chroot without CAP_SYS_ADMIN, Linux is_path_reachable) */
bool mount_id_in_namespace(uint32_t id) {
    if (mntns_now() == &init_mntns && (id == 21 || id == 27 || id == 29 || id == 30 || id == 31 || id == 32 || id == 33)) return true;   /* the host root's fixed lines */
    if (mntns_now() != &init_mntns && id == 21) return true;
    for (struct mount* m = mounts; m; m = m->next) if (!m->detached && entry_id(m) == id) return true;
    return false;
}
uint64_t mount_statx_id(const char* path, uint64_t dev) {
    struct mount* m = path && path[0] == '/' ? mount_find(path, NULL) : NULL;
    return m ? entry_id(m) : 20 + dev;
}
/* abi3b: atime on read and readdir (Linux touch_atime + relatime_need_update) for files of mounted filesystems that set
 * attributes (tmpfs, ext4 mounts, FUSE): not with O_NOATIME, noatime, nodiratime for directories, a read-only mount; with
 * relatime (the default) only when atime is not newer than mtime/ctime or older than a day; strictatime always. The root
 * filesystem keeps noatime (its statfs says ST_NOATIME): no inode write per first read there. */
void mount_file_accessed(const char* path, fat32_file_t* file, uint64_t open_flags) {
    if (!file->mount || (open_flags & 0x40000)) return;
    struct mount* view = mount_find(path, NULL); if (!view || view->virtual_mount) return;
    uint64_t mf = view->flags;
    if ((mf & MS_NOATIME) || (file->is_dir && (mf & MS_NODIRATIME))) return;
    struct mount* fs = thawed_by_id(file->mount);
    if (!fs || !fs->ops || !fs->ops->setattr || fs->dead || readonly(view) || readonly(fs) || file->detached) return;
    if (mnt_refresh_file(file)) return;
    int64_t now = (int64_t)native_realtime_ns();
    if (!(mf & MS_STRICTATIME) && file->atime > file->mtime && file->atime > file->ctime && now - file->atime < 24LL * 3600 * 1000000000LL) return;
    if (file->atime == now) return;
    struct mount_attr attr; memset(&attr, 0, sizeof(attr));
    attr.valid = EXT4_ATTR_ATIME | EXT4_ATTR_CTIME; attr.atime = now; attr.ctime = file->ctime;   /* (the change time stays) */
    setattr_file(file, &attr);   /* (restores the mount layer's fields of the handle) */
}
bool mount_path_nodev(const char* path) { struct mount* m = mount_find(path, NULL); return m && (m->flags & MS_NODEV); }
bool mount_path_nosymfollow(const char* path) { struct mount* m = mount_find(path, NULL); return m && (m->flags & MS_NOSYMFOLLOW); }   /* abi3b */
bool mount_virtual_nodev(const char* path) {   /* device nodes shown by a nodev view are not opened (EACCES) */
    struct mount* m = mntns_now()->virtual_count ? mount_find(path, NULL) : NULL;
    return m && m->virtual_mount && (m->flags & MS_NODEV);
}
/* tmpfs: its files' data is their page cache (shmem.c memory_file_disk_get/find) */
struct memory_file* mount_file_cache(const fat32_file_t* disk, bool create) {
    struct mount* m = mount_by_id(disk->mount);
    m = mount_superblock(m);
    return m && m->ops && m->ops->cache && !m->dead ? m->ops->cache(m, disk, create) : NULL;
}
/* ---- extended attributes on mounted filesystems with an xattr operation (tmpfs, overlay, FUSE): get/set/list/remove
 * with Linux's namespace rules (fs/xattr.c xattr_permission): user.* on regular files and directories with read or
 * write permission (sticky directories: owner or CAP_FOWNER), trusted.* with CAP_SYS_ADMIN (others do not even list
 * them), security.* readable by all and written with CAP_SYS_ADMIN (security.capability: CAP_SETFCAP). Returns false
 * when the target is not on such a filesystem (fsext.c answers as before). ---- */
#define XATTR_SIZE_MAX 65536U
static int xattr_permission(const fat32_file_t* f, const char* name, bool write) {
    struct credentials* c = credentials_current();
    if (write && (f->iflags & 0x30U)) return -1;   /* abi3b: immutable / append-only (Linux xattr_permission; LTP setxattr03) */
    if (!strncmp(name, "trusted.", 8)) return capable(CAP_SYS_ADMIN) ? 0 : write ? -1 : -61;
    if (!strncmp(name, "security.", 9)) {
        if (!write) return 0;
        if (!strcmp(name, "security.capability")) return credentials_capable(c, credentials_namespace(c), 31) ? 0 : -1;
        return capable(CAP_SYS_ADMIN) ? 0 : -1;
    }
    if (!strncmp(name, "user.", 5)) {
        uint32_t type = f->mode & S_IFMT;
        if (type != S_IFREG && type != S_IFDIR) return write ? -1 : -61;
        if (write && type == S_IFDIR && (f->mode & S_ISVTX) && mount_current_uid() != f->uid && !capable_on(f, CAP_FOWNER)) return -1;
        return mnt_permission(f, write ? DISK_MAY_WRITE : DISK_MAY_READ);
    }
    return -95;   /* system.* (POSIX ACLs) and unknown namespaces */
}
bool mount_xattr(uint64_t call, struct registers* r, int64_t* result) {
    bool by_fd = call == 190 || call == 193 || call == 196 || call == 199;
    bool follow = !(call == 189 || call == 192 || call == 195 || call == 198);
    fat32_file_t file; RESOLVED(t);
    if (by_fd) {   /* files of mounts with xattrs, and of the ext4 root (ext4.c: in the inode body) */
        struct open_file* f = kernel_file(r->rdi); if (!f) return false;
        fat32_file_t* d = kernel_file_disk(f); if (!d || (!d->mount && !disk_posix())) return false;
        file = *d; if (d->mount) mnt_refresh_file(&file); else disk_refresh_file(&file);
    } else {
        if (resolve_at(AT_FDCWD, r->rdi, follow, false, &t)) return false;
        if (!t.disk && !t.bound && disk_posix() && !proc_path(t.path) && device_lookup(t.path) < 0 && mnt_lookup(t.path, &t.file) && !t.file.mount) t.disk = true;   /* an ext4 root file */
        if (!t.disk || (!t.mounted && !disk_posix())) return false;
        file = t.file;
    }
    struct mount* m = file.mount ? mount_superblock(mount_by_id(file.mount)) : NULL;
    if (file.mount && (!m || !m->ops || !m->ops->xattr)) return false;
    if (m && m->dead) { *result = (m->ops->flags & MOUNT_FUSE) ? -107 : -5; return true; }
#define XATTR_OP(op, nm, val, sz, fl) (m ? m->ops->xattr(m, &file, (op), (nm), (val), (sz), (fl)) : ext4_xattr(&file, (op), (nm), (val), (sz), (fl)))
    bool list = call >= 194 && call <= 196, set = call >= 188 && call <= 190, remove = call >= 197;
    char name[256];
    if (!list) {
        for (unsigned i = 0; ; i++) {
            if (i == sizeof(name)) { *result = -34; return true; }
            if (r->rsi > ~0ULL - i || !accessible(r->rsi + i, 1, false)) { *result = -14; return true; }
            if (!(name[i] = (char)uget8(r->rsi + i))) break;
        }
        if (!name[0]) { *result = -34; return true; }
        int e = xattr_permission(&file, name, set || remove); if (e) { *result = e; return true; }
        if ((set || remove) && (m ? readonly(m) : disk_is_readonly())) { *result = -30; return true; }
    }
    if (set) {
        uint64_t size = r->r10, flags = r->r8;
        if (flags & ~3ULL) { *result = -22; return true; }
        if (size > XATTR_SIZE_MAX) { *result = -7; return true; }
        void* value = size ? (void*)arena_alloc(size) : NULL; if (size && !value) { *result = -12; return true; }
        if (size && (!accessible(r->rdx, size, false) || copy_from_user(value, (const void*)r->rdx, size))) { arena_free((uint64_t)value, size); *result = -14; return true; }
        *result = XATTR_OP(1, name, value, size, (unsigned)flags);
        if (size) arena_free((uint64_t)value, size);
        return true;
    }
    if (remove) { *result = XATTR_OP(3, name, NULL, 0, 0); return true; }
    uint64_t address = list ? r->rsi : r->rdx, size = list ? r->rdx : r->r10;
    if (size > XATTR_SIZE_MAX) size = XATTR_SIZE_MAX;
    void* buffer = size ? (void*)arena_alloc(size) : NULL; if (size && !buffer) { *result = -12; return true; }
    int64_t n = XATTR_OP(list ? 2 : 0, list ? NULL : name, buffer, size, 0);
    if (list && n > 0 && size) {   /* trusted.* names are listed for CAP_SYS_ADMIN only */
        char* p = buffer; uint64_t out = 0;
        for (uint64_t at = 0; at < (uint64_t)n;) {
            unsigned len = strlen(p + at) + 1;
            if (strncmp(p + at, "trusted.", 8) || capable(CAP_SYS_ADMIN)) { for (unsigned i = 0; i < len; i++) p[out + i] = p[at + i]; out += len; }
            at += len;
        }
        n = (int64_t)out;
    }
    if (n > 0 && size) {
        if (!accessible(address, (uint64_t)n, true) || copy_to_user((void*)address, buffer, (uint64_t)n)) n = -14;
    }
    if (size) arena_free((uint64_t)buffer, size);
    *result = n; return true;
}
/* renameat2 RENAME_EXCHANGE / RENAME_WHITEOUT on one mounted filesystem (kernel.c file_rename checked the rest) */
int mount_rename2(const char* from, const char* to, unsigned flags, fat32_file_t* moved, fat32_file_t* replaced) {
    TARGET(a); TARGET(b);
    if (!translate(from, &a) || !translate(to, &b) || a.virtual_path || b.virtual_path || !a.fs || a.fs != b.fs) return -18;
    if (!a.rest[0] || !b.rest[0]) return -16;
    if (readonly(a.fs) || readonly(a.m) || readonly(b.m)) return -30;
    if (a.fs->dead) return -5;
    memset(moved, 0, sizeof(*moved)); memset(replaced, 0, sizeof(*replaced));
    int e = a.fs->ops->rename(a.fs, a.rest, b.rest, flags, moved, replaced);
    if (!e) { stamp(NULL, a.fs, moved, false); if (replaced->ino || replaced->detached) stamp(NULL, a.fs, replaced, false); }
    return e;
}
/* ---- overlay.c: its layers are directories of other filesystems ---- */
void mount_stamp(struct mount* fs, fat32_file_t* f) { stamp(NULL, fs, f, false); }
/* path (internal, canonical) as (the filesystem instance or NULL for the root filesystem, the path inside it) */
int mount_resolve_layer(const char* path, struct mount** fs, char* rest) {
    TARGET(t);
    if (!translate(path, &t)) { *fs = NULL; strcpy(rest, path); return 0; }
    if (t.virtual_path) return -22;   /* proc, sys, dev views are not layers */
    if (!t.fs) { *fs = NULL; strcpy(rest, t.full); return 0; }
    if (t.fs->dead) return -5;
    *fs = t.fs; strcpy(rest, t.rest); return 0;
}
void mount_layer_get(struct mount* fs) { fs->sb_users++; }      /* a layer keeps its filesystem (unmounting its entry orphans it) */
void mount_layer_put(struct mount* fs) { sb_put(fs, false); }
/* kernel.c: an existing file of a mount is opened for writing (or O_TRUNC): the driver may move it first (copy-up) */
int mount_open_write(const char* path, fat32_file_t* entry, uint64_t flags) {
    if (!entry->mount) return 0;
    struct mount* m = mount_superblock(mount_by_id(entry->mount));
    if (!m || !m->ops || !m->ops->open || m->dead) return 0;
    TARGET(t);
    if (!translate(path, &t) || t.virtual_path || t.fs != m) return 0;
    if (readonly(m) || readonly(t.m)) return -30;
    int e = m->ops->open(m, t.rest, entry, flags);
    if (!e) stamp(t.m, m, entry, !t.rest[0] || (t.m->bound && !strcmp(t.rest, t.m->subdir)));
    return e;
}