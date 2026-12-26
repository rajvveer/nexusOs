/* Mounted filesystems beside the root: see mount.h.
 *
 * Routing: vfs.h redirects the kernel's fat32_ and disk_ calls (outside vfs.c and this file) to the mnt_* functions
 * below. A path is resolved through the mounts it crosses, as Linux walks it (find_in): a mount over a directory hides
 * the older mounts below that directory. A handle carries its mount id. The root filesystem keeps its own code (vfs.c:
 * FAT32 or ext4) untouched.
 *
 * Policy: mount(2) needs CAP_SYS_ADMIN over the owner of the caller's mount namespace (a user namespace's root gets the
 * types Linux gives it), except FUSE mounts with nosuid,nodev, user_id = the caller, on a directory the caller may write
 * (what fusermount allows). Removable media go through the root disk service nexus-diskd (desk3b); the old desktop-user
 * rule (a hot-plugged USB block device nosuid,nodev at /media/<user>/<name>, the directory made and removed by the kernel)
 * only with the boot option mount.allow_user_block=1. Such mounts record their owner, who may unmount them. umount2
 * honours MNT_DETACH (lazy: unreachable at once, the filesystem released when no file, cwd or mapping uses it), MNT_FORCE
 * (FUSE: the connection is aborted) and EBUSY otherwise. MS_REMOUNT switches ro/rw and the per-mount flags, MS_BIND makes
 * a directory (or a file) visible elsewhere, MS_MOVE moves a mount with everything below it.
 *
 * Propagation follows Linux (Documentation/filesystems/sharedsubtree.rst): every entry, and every namespace's root, has a
 * peer group and a master group; what is mounted on or unmounted from a shared entry happens on its peers and on the
 * slaves of its group too (graft, mark_copies). Android's container needs it (vold's mounts reach every app's /storage),
 * container engines switch it off or make it one-way. One difference: a copy of the initial namespace starts as a slave of
 * its root although it says shared:1 as on a systemd host, so nothing a container mounts ever comes back to the desktop
 * unless "/" was made shared explicitly.
 *
 * Locking: the big kernel lock. Driver calls and write-back sleep and drop it, so whatever a function keeps over such a
 * call is pinned (mount.h pins/syncers) or looked up again. A FUSE daemon answers when it likes and may unmount its own
 * filesystem meanwhile: the superblock stays until the last operation has left its driver. */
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
#define MAX_MOUNTS 16384          /* all namespaces together: Android gives every app process its own copy of ~40 mounts */
#define MAX_NAMESPACE_MOUNTS 4096
static void root_source(char* out);
const char* mount_virtual_path(const char* path, char* buffer);

/* Mount namespaces (CLONE_NEWNS): each holds its own list of mount entries; `mounts` below is always the list of the
 * running task's namespace (filesystem_state.mntns, kernel.c). A filesystem instance (superblock) is the entry that
 * mounted it (ops != NULL, bound == NULL); copies in other namespaces and bind mounts refer to it through `bound` and
 * keep it alive (sb_users): it is torn down when its last entry goes, wherever that is. Superblocks whose own entry
 * was unmounted while others or open files still use them stay on `orphans`. */
struct mnt_namespace {
    unsigned references, total, virtual_count;   /* entries; those that are kernel views (proc, sysfs, cgroup2, devpts, /dev nodes) */
    uint64_t inode;
    struct user_namespace* owner;          /* CAP_SYS_ADMIN over the namespace is checked against it */
    struct mount* tail;                    /* the last entry of the list that starts at `root` */
    bool host_copy;                        /* its root is still as copied from the initial one: says shared:1, only receives */
    struct mount* pivoted;                 /* the entry that shows the last pivot_root's old root, at put_old... */
    char pivoted_from[FAT32_PATH_MAX];     /* ...and that root's path (an open "/" from before still names it) */
    struct mount* rooted;                  /* the mount a pivot_root made the namespace's root; NULL: "/" */
    struct mnt_namespace* next_ns;
    uint64_t event;                        /* abi3b: Linux ns->event: every change of its table counts (touch_namespace) */
    struct mount root;                     /* the root filesystem: what everything else is mounted on (id 1) */
};
#define HOST_GROUP 1u                      /* the initial root's peer group; numbers below 10 are the kernel's own mounts */
static struct mnt_namespace init_mntns = {.references = 1, .inode = 0xF0000000U - 8U, .tail = &init_mntns.root,
    .root = {.id = 1, .path_length = 1, .path = "/", .home = &init_mntns, .group = HOST_GROUP, .dev_number = 1, .owner = ~0U}};
static struct mnt_namespace* all_namespaces = &init_mntns;
static bool host_shared;                   /* "/" of the initial namespace was made shared by a program: a real peer group */
static struct mount* orphans;              /* superblocks without an entry of their own, still bound elsewhere or in use */
static unsigned all_entries, leaving;      /* entries of all namespaces; those marked detached (reap_detached) */
static uint64_t next_mntns_inode = 0xF0200000ULL;
struct mnt_namespace* filesystem_mntns(struct filesystem_state* state);   /* kernel.c */
static struct mnt_namespace* mntns_now(void) { struct mnt_namespace* ns = filesystem_mntns(NULL); return ns ? ns : &init_mntns; }
#define mounts (mntns_now()->root.next)
/* abi3b: Linux touch_mnt_namespace: a mount, unmount, move or change of flags. /proc/PID/mounts and mountinfo of that
 * namespace, opened or read before it, poll EPOLLPRI|EPOLLERR until they are read again (proc.c proc_handle_ready). */
static void touch_namespace(struct mnt_namespace* ns) { ns->event++; event_source_changed(ns, 2 | 8); }
uint64_t mntns_event(struct mnt_namespace* ns) { return ns->event; }
struct user_namespace* mntns_owner(struct mnt_namespace* ns) { return ns ? ns->owner : NULL; }   /* NULL: the initial user namespace */
static bool strictatime_used;              /* some mount has MS_STRICTATIME (mount_file_accessed) */
#define FOR_ALL_NODES(m) for (struct mnt_namespace* ns_ = all_namespaces; ns_; ns_ = ns_->next_ns) for (struct mount* m = &ns_->root; m; m = m->next)   /* roots too */
#define FOR_ALL_MOUNTS(m) for (struct mnt_namespace* ns_ = all_namespaces; ns_; ns_ = ns_->next_ns) for (struct mount* m = ns_->root.next; m; m = m->next)
static unsigned next_id = 2, next_group = 10, anonymous_minor = 40;
unsigned mount_count(void) {
    unsigned total = 0;
    for (struct mount* m = mounts; m; m = m->next) if (!m->detached) total++;
    return total;
}
uint32_t mount_current_uid(void) { return credentials_kernel_id(credentials_current(), false, 3); }
uint32_t mount_current_gid(void) { return credentials_kernel_id(credentials_current(), true, 3); }
/* A driver's inode number: ino, with generation as its upper 32 bits (FUSE node ids, large FAT slots). */
uint64_t mount_identity(const fat32_file_t* f) { uint64_t id = (uint64_t)f->generation << 32 | f->ino; return id ? id : 1; }
/* What the kernel knows a file by. A FUSE daemon reports any inode number it likes, one for several files or another one
 * later: there it is the node (fuse.c fill), except for a directory's entries, which are only names with a number yet. */
static uint64_t kernel_inode(const struct mount* m, const fat32_file_t* f) {
    return MOUNT_INO(m, (m->ops->flags & MOUNT_FUSE) && f->first != 0xFFFFFFFFu ? f->dir_lba : mount_identity(f));
}
static bool capable(unsigned capability) { return credentials_capable(credentials_current(), NULL, capability); }
/* credentials.c: a capability over a file counts in the caller's user namespace when the
 * file's owner and group are mapped there (Linux capable_wrt_inode_uidgid) */
bool credentials_capable_wrt(uint32_t uid, uint32_t gid, unsigned capability);
bool credentials_access_capable_wrt(struct credentials* c, uint32_t uid, uint32_t gid, unsigned capability);
#define capable_on(f, cap) credentials_capable_wrt((f)->uid, (f)->gid, (cap))

/* ---- table ---- */
static uint64_t load64(const char* p) { uint64_t value; __builtin_memcpy(&value, p, sizeof(value)); return value; }
static void set_path(struct mount* m, const char* path) {
    if (path != m->path) strcpy(m->path, path);
    m->path_length = strlen(m->path); m->path_tail = m->path_length >= 8 ? load64(m->path + m->path_length - 8) : 0;
    const char* base = m->path + m->path_length; while (base > m->path && base[-1] != '/') base--;
    strncpy(m->root_name, *base ? base : "/", sizeof(m->root_name) - 1); m->root_name[sizeof(m->root_name) - 1] = 0;
}
static bool prefix_of(const struct mount* m, const char* path, unsigned length) {   /* path is the mount point or below it */
    unsigned n = m->path_length;
    if (n == 1) return true;
    if (n > length || (path[n] && path[n] != '/') || (n >= 8 && load64(path + n - 8) != m->path_tail)) return false;
    return !strncmp(path, m->path, n);
}
/* The entry whose filesystem a path is in: from the namespace's root, the mount standing earliest on the rest of the
 * path, again from there, and so on (Linux's path walk). Entries follow the ones they are mounted on in the list. */
static struct mount* find_in(struct mnt_namespace* ns, const char* path) {
    struct mount* at = &ns->root; unsigned length = strlen(path);
    for (;;) {
        struct mount* next = NULL;
        for (struct mount* m = at->next; m; m = m->next)
            if (m->above == at && !m->detached && (!next || m->path_length < next->path_length) && prefix_of(m, path, length)) next = m;
        if (!next) return at;
        at = next;
    }
}
struct mount* mount_find(const char* path, const char** rest) {
    struct mnt_namespace* ns = mntns_now();
    if (!ns->root.next || !path || path[0] != '/') return NULL;
    struct mount* m = find_in(ns, path);
    if (m == &ns->root) return NULL;
    if (rest) { const char* r = path + m->path_length; while (*r == '/') r++; *rest = r; }
    return m;
}
static struct mount* entry_at(const char* path) {   /* the topmost entry mounted exactly at path */
    struct mount* m = mount_find(path, NULL); return m && m->path_length == strlen(path) ? m : NULL;
}
static struct mount* id_cache[256];   /* every file operation looks its mount up by id (entry_free clears) */
struct mount* mount_by_id(unsigned id) {   /* handles carry superblock ids, which may live in any namespace */
    struct mount* m = id_cache[id & 255];
    if (m && m->id == id) return m;
    FOR_ALL_MOUNTS(c) if (c->id == id) return id_cache[id & 255] = c;
    for (m = orphans; m; m = m->next) if (m->id == id) return id_cache[id & 255] = m;
    return NULL;
}
static unsigned new_id(void) {   /* from the first wrap on, ids of mounts that still exist or have open files are passed over */
    static bool wrapped; unsigned id;
    do { id = next_id++; if (next_id >= MOUNT_IDS) { next_id = 2; wrapped = true; } } while (wrapped && (mount_by_id(id) || kernel_mount_busy(id)));
    return id;
}
/* A superblock is pinned over the driver calls of path operations: a lazy unmount meanwhile must not free it. */
static void unpin(struct mount* sb) { sb->pins--; }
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
static struct mount* enter(unsigned id) {   /* a handle's filesystem after any freeze, pinned (unpin); NULL: gone or dead */
    struct mount* m = mount_by_id(id);
    while (m && filesystem_of_frozen(m) && may_wait()) { kernel_io_sleep(&thaw_channel, native_clock_ns() + 20000000ULL); m = mount_by_id(id); }
    if (!m || m->dead) return NULL;
    m->pins++; return m;
}
void mount_freeze_device(struct block_device* dev, bool freeze) {
    FOR_ALL_MOUNTS(m) if (m->part && m->part->dev == dev) m->frozen = freeze;
    for (struct mount* m = orphans; m; m = m->next) if (m->part && m->part->dev == dev) m->frozen = freeze;
    if (!freeze) task_wake_channel(&thaw_channel);
}
bool mount_path(const char* path) { struct mount* m = mount_find(path, NULL); return m && !m->virtual_mount && (m->ops || m->bound); }
static bool readonly(const struct mount* m) {   /* an entry (or what it shows) is read-only */
    return (m->flags & MS_RDONLY) || m->dead || (m->part && m->part->dev->read_only) || (m->bound && readonly(m->bound));
}
bool disk_file_readonly(const fat32_file_t* file) {
    if (!file->mount) return disk_is_readonly();
    struct mount* m = mount_by_id(file->mount);
    return !m || readonly(m);
}
uint64_t disk_file_max_size(const fat32_file_t* file) {
    if (!file->mount) return disk_max_file_size();
    struct mount* m = mount_by_id(file->mount);
    return m && m->ops && m->ops->max_file_size ? m->ops->max_file_size : 0xFFFFFFFFULL;
}

/* ---- path translation for bind mounts ----
 * A mount resolves a path to (filesystem mount or NULL for the root fs, path below that filesystem's root). */
/* abi3b: rest and full are PATH_MAX buffers (kpath.c). TARGET(t, failure) declares a target with both, released at scope exit;
 * without memory the function returns `failure`. In a namespace without mounts translate() says false and needs neither. */
struct target { struct mount *m, *fs; bool virtual_path, root; char *rest, *full, name[256]; };   /* root: the mount point itself, called name */
static void target_done(struct target* t) { kpath_free(t->rest); kpath_free(t->full); }
static bool target_room(struct target* t) {
    t->rest = t->full = NULL; if (!mounts) return true;
    t->rest = kpath_alloc(); t->full = kpath_alloc(); return t->rest && t->full;
}
#define TARGET(t, failure) struct target t __attribute__((cleanup(target_done))); if (!target_room(&t)) return failure
static bool translate(const char* path, struct target* t) {
    const char* rest = NULL; t->m = mount_find(path, &rest); t->fs = NULL; t->name[0] = 0; t->virtual_path = t->root = false;
    while (t->m && filesystem_of_frozen(t->m) && may_wait()) {   /* a suspended dm device below: wait, then resolve again */
        kernel_io_sleep(&thaw_channel, native_clock_ns() + 20000000ULL); t->m = mount_find(path, &rest);
    }
    if (!t->m) return false;
    if (!t->rest) { t->virtual_path = true; return true; }   /* (mounted since target_room: not without a buffer) */
    t->rest[0] = t->full[0] = 0;
    struct mount* m = t->m;
    t->root = !rest[0]; if (t->root) strcpy(t->name, m->root_name);
    if (m->virtual_mount) { t->virtual_path = true; strcpy(t->full, "/"); return true; }   /* proc/sys/dev views: no driver here */
    if (m->bound || !m->ops) {   /* bind: prefix the source directory */
        if (strlen(m->subdir) + strlen(rest) + 3 > FAT32_PATH_MAX) { t->virtual_path = true; return true; }   /* longer than any path: nothing is there */
        strcpy(t->rest, m->subdir);
        if (rest[0]) { if (t->rest[0]) strcat(t->rest, "/"); strcat(t->rest, rest); }
        t->fs = m->bound;
        if (!t->fs) { strcpy(t->full, "/"); strcat(t->full, t->rest); }   /* a root-filesystem directory */
        return true;
    }
    t->fs = m; strcpy(t->rest, rest);
    return true;
}
/* After a driver produced a handle: identity, mount id, root naming. */
static uint8_t kind_of(uint32_t mode) {   /* the kernel's native kinds (ext4 mode_kind): symlinks, sockets, fifos, devices */
    switch (mode & 0170000) { case 0140000: return 1; case 0120000: return 2; case 0010000: return 3; case 0020000: return 4; case 0060000: return 5; default: return 0; }
}
static void stamp(struct mount* fs, fat32_file_t* f, const char* name) {   /* name: of the mount point, for a root */
    f->mount = fs->id; f->native_kind = kind_of(f->mode);
    if (!f->dir_lba) f->dir_lba = MOUNT_ROOT_LBA;
    f->native_ino = kernel_inode(fs, f);
    if (name) { strncpy(f->name, name, FAT32_LFN_MAX); f->name[FAT32_LFN_MAX] = 0; }
}
static int fs_lookup(struct mount* fs, const char* rest, const char* name, fat32_file_t* out) {
    if (fs->dead) return fs->ops && (fs->ops->flags & MOUNT_FUSE) ? -107 : -5;   /* a dead FUSE daemon: ENOTCONN */
    memset(out, 0, sizeof(*out)); fs->pins++;
    int error = fs->ops->lookup(fs, rest, out);
    if (!error) stamp(fs, out, name);
    unpin(fs); return error;
}

/* The place on the root filesystem of a path that the mounts leave to it: itself, or below a bind of a root directory its
 * source; "" (nothing is found there) when that is longer than any path. `full`: a path buffer. */
static const char* root_place(const char* path, char* full) {
    const char* rest = NULL; struct mount* m = mounts ? mount_find(path, &rest) : NULL;
    if (!m || m->ops) return path;
    full[0] = 0; if (strlen(m->subdir) + strlen(rest) + 3 > FAT32_PATH_MAX) return full;
    strcpy(full, "/"); strcat(full, m->subdir);
    if (rest[0]) { if (full[1]) strcat(full, "/"); strcat(full, rest); }
    return full;
}
/* A tmpfs file bind follows its inode. Refresh by inode and generation even after unlink, using
 * the name of the mount point for the caller's path. Neither tmpfs lookup nor refresh sleeps. */
static int target_lookup(const struct target* t, fat32_file_t* out) {
    if (!t->m->file_pin) return fs_lookup(t->fs, t->rest, t->root ? t->name : NULL, out);
    if (!t->root) return -20;
    if (t->fs->dead) return -5;
    *out = t->m->file_pin->disk;
    int error = t->fs->ops->refresh(t->fs, out);
    if (!error) stamp(t->fs, out, t->name);
    return error;
}
/* ---- fat32_* / disk_* routing ---- */
bool mnt_lookup(const char* path, fat32_file_t* out) {
    TARGET(t, false);
    if (!translate(path, &t)) { bool found = disk_lookup(path, out); if (found) out->mount = 0; return found; }
    if (t.virtual_path) return false;   /* proc.c / device.c serve it */
    if (!t.fs) {
        bool found = disk_lookup(t.full, out); if (!found) return false;
        out->mount = 0;
        if (t.root) { strncpy(out->name, t.name, FAT32_LFN_MAX); out->name[FAT32_LFN_MAX] = 0; }
        return true;
    }
    return target_lookup(&t, out) == 0;
}
int mnt_lookup_status(const char* path, fat32_file_t* out) {
    TARGET(t, -12);
    if (!translate(path, &t)) { int r = disk_lookup_status(path, out); if (!r) out->mount = 0; return r; }
    if (t.virtual_path) return -2;
    if (!t.fs) { int r = disk_lookup_status(t.full, out); if (!r) { out->mount = 0; if (t.root) strcpy(out->name, t.name); } return r; }
    int error = target_lookup(&t, out);
    return !error ? 0 : error == -2 || error == -20 || error == -36 ? -2 : t.fs->ops && (t.fs->ops->flags & MOUNT_FUSE) ? error : -5;   /* a daemon's own words (ENOTCONN: it is gone) */
}
int mnt_refresh_file(fat32_file_t* file) {
    if (!file->mount) return disk_refresh_file(file);
    struct mount* m = enter(file->mount); if (!m) return -1;
    int error = 0;
    if (!file->detached && m->ops->refresh) {
        char name[FAT32_LFN_MAX + 1]; strcpy(name, file->name);
        error = m->ops->refresh(m, file);
        if (!error) stamp(m, file, file->dir_lba == MOUNT_ROOT_LBA ? name : NULL);
    }
    unpin(m); return error ? -1 : 0;
}
/* Extended attributes of a file on a mount whose driver keeps them (vfs.c do_xattr has checked the caller):
 * op 0 get, 1 set, 2 list (flags: trusted.* too), 3 remove. */
bool mnt_file_xattrs(const fat32_file_t* file) {
    struct mount* m = file->mount ? mount_by_id(file->mount) : NULL;
    return m && m->ops && m->ops->xattr;
}
int64_t mnt_file_xattr(fat32_file_t* file, unsigned op, const char* name, void* value, uint64_t size, unsigned flags) {
    struct mount* m = file->mount ? enter(file->mount) : NULL;
    if (!m) { m = mount_by_id(file->mount); return m && m->ops && (m->ops->flags & MOUNT_FUSE) ? -107 : -5; }
    int64_t r = !m->ops->xattr ? -95 : (op == 1 || op == 3) && readonly(m) ? -30 : m->ops->xattr(m, file, op, name, value, size, flags);
    file->mount = m->id; unpin(m);
    if (r >= 0 && (op == 1 || op == 3)) mnt_refresh_file(file);   /* an ACL change also changes the mode */
    return r;
}
int32_t mnt_read_file(fat32_file_t* file, uint64_t offset, uint64_t length, void* buffer) {
    if (!file->mount) return disk_read_file(file, offset, length, buffer);
    struct mount* m = enter(file->mount); if (!m) return -1;
    if (length > 0x7FFFFFFFULL) length = 0x7FFFFFFFULL;
    int64_t r = m->ops->read(m, file, offset, length, buffer);
    file->mount = m->id; unpin(m);
    return r < 0 ? -1 : (int32_t)r;
}
static struct { unsigned mount; uint64_t ino, next_index, cookie, used; } dir_cursors[16];
static uint64_t dir_clock;
int mnt_read_dir_at(const fat32_file_t* dir, uint64_t* cookie, fat32_file_t* out) {
    if (!dir->mount) { int r = disk_read_dir_at(dir, cookie, out); if (r > 0) out->mount = 0; return r; }
    struct mount* m = enter(dir->mount); if (!m) return -1;
    memset(out, 0, sizeof(*out));
    int r = m->ops->readdir(m, dir, cookie, out);
    if (r > 0) stamp(m, out, NULL);
    unpin(m); return r < 0 ? -1 : r;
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
    uint64_t at = dir_cursors[pick].next_index, cookie = dir_cursors[pick].cookie;   /* copies: the reads wait, and somebody else may take the entry meanwhile */
    fat32_file_t skip;
    int r = 1;
    for (; r == 1 && at < index; at++) r = mnt_read_dir_at(dir, &cookie, &skip);
    if (r == 1) r = mnt_read_dir_at(dir, &cookie, out);
    if (dir_cursors[pick].mount != dir->mount || dir_cursors[pick].ino != dir->ino) return r;
    if (r == 1) { dir_cursors[pick].next_index = at + 1; dir_cursors[pick].cookie = cookie; } else dir_cursors[pick].mount = 0;
    return r;
}
static int create_in(const char* path, uint32_t mode, uint32_t rdev, const char* link_target, fat32_file_t* out, bool posix_ids) {
    TARGET(t, -12);
    if (!translate(path, &t)) return 1;   /* not mine */
    if (t.virtual_path) return -2;        /* nothing is created in proc/sys/dev views */
    if (!t.fs) return 2;                  /* bind of a root directory: the caller uses the root (root_place) */
    if (readonly(t.fs) || readonly(t.m)) return -30;
    if (t.root || !t.rest[0]) return -17;
    uint32_t uid = mount_current_uid(), gid = mount_current_gid();
    if (posix_ids && (mode & S_IFMT) != S_IFLNK) mode = (mode & S_IFMT) | (mode & 07777 & ~filesystem_umask());
    /* setgid directories pass their group on (POSIX filesystems) */
    t.fs->pins++;
    if (t.fs->ops->flags & MOUNT_POSIX) {
        char* parent = t.full; strcpy(parent, t.rest); char* slash = s_strrchr(parent, '/');   /* (full: for binds of root directories only) */
        if (slash) *slash = 0; else parent[0] = 0;
        fat32_file_t dir;
        if (!fs_lookup(t.fs, parent, NULL, &dir) && (dir.mode & S_ISGID)) {
            gid = dir.gid;
            if ((mode & S_IFMT) == S_IFDIR) mode |= S_ISGID;
            else if (posix_ids && (mode & (S_ISGID | 010)) == (S_ISGID | 010) && !credentials_in_group(credentials_current(), gid, false) && !capable_on(&dir, CAP_FSETID))
                mode &= ~S_ISGID;   /* abi3b: a non-member's file in a set-group-ID directory loses S_ISGID (Linux mode_strip_sgid; LTP creat09) */
        }
    }
    memset(out, 0, sizeof(*out));
    int error = t.fs->dead ? -5 : t.fs->ops->create(t.fs, t.rest, mode, uid, gid, rdev, link_target, out);
    if (!error) stamp(t.fs, out, NULL);
    unpin(t.fs); return error;
}
static int fat_create_code(int error) { return !error ? 0 : error == -17 ? -2 : error == -2 || error == -20 ? -3 : error == -28 ? -4 : -1; }
int mnt_create_path(const char* path, bool is_dir, fat32_file_t* out) {
    int r = create_in(path, is_dir ? S_IFDIR | 0777 : S_IFREG | 0666, 0, NULL, out, true);
    if (r == 1 || r == 2) { KPATH(full, -1); int e = disk_create_path(root_place(path, full), is_dir, out); if (!e) out->mount = 0; return e; }
    return fat_create_code(r);
}
int mnt_create_socket_path(const char* path, fat32_file_t* out) {
    int r = create_in(path, S_IFSOCK | 0777, 0, NULL, out, true);
    if (r == 1 || r == 2) { KPATH(full, -1); int e = disk_create_socket_path(root_place(path, full), out); if (!e) out->mount = 0; return e; }
    return fat_create_code(r);
}
int mnt_create_node(const char* path, uint32_t mode, uint32_t rdev, const char* target, fat32_file_t* out) {
    int r = create_in(path, mode, rdev, target, out, true);   /* (nodev: nodes may be created, they just cannot be opened as devices) */
    if (r == 1 || r == 2) { KPATH(full, -12); int e = disk_create_node(root_place(path, full), mode, rdev, target, out); if (!e) out->mount = 0; return e; }
    return r;
}
int mnt_write_file(fat32_file_t* file, uint64_t offset, uint64_t length, const void* buffer) {
    if (!file->mount) return disk_write_file(file, offset, length, buffer);
    if (length > 0x7FFFFFFFULL) return -1;
    struct mount* m = enter(file->mount); if (!m) return -1;
    int64_t r = readonly(m) ? -30 : m->ops->write(m, file, offset, length, buffer);
    file->mount = m->id; unpin(m);
    return r == -28 ? -2 : r < 0 ? -1 : (int)r;
}
/* fuse.c, beside its mount_ops */
int fuse_open(struct mount* m, const fat32_file_t* file, uint64_t flags); int fuse_access(struct mount* m, const fat32_file_t* file, unsigned mask, bool real_ids); void fuse_abort(struct mount* m);
int mnt_open_file(const fat32_file_t* file, uint64_t flags) {
    if ((flags & 0x200000) || !mount_waits_for_daemon(file)) return 0;   /* (not for O_PATH) */
    struct mount* m = enter(file->mount); if (!m) return -107;
    int error = fuse_open(m, file, flags); unpin(m); return error;
}
int mnt_fsync_file(fat32_file_t* file) {   /* fsync(2), after the pages were written: a FUSE daemon has buffers of its own (the other drivers: disk_sync) */
    if (!mount_waits_for_daemon(file)) return 0;
    struct mount* m = enter(file->mount); if (!m) return -107;
    int error = m->ops->fsync(m, file); unpin(m); return error;
}
int mnt_truncate_file(fat32_file_t* file, uint64_t size) {
    if (!file->mount) return disk_truncate_file(file, size);
    struct mount* m = enter(file->mount); if (!m) return -1;
    int r = readonly(m) ? -30 : m->ops->truncate(m, file, size);
    file->mount = m->id; unpin(m);
    return r == -28 ? -2 : r ? -1 : 0;
}
static int unlink_in(const char* path, int directory, fat32_file_t* victim) {
    TARGET(t, -12);
    if (!translate(path, &t)) return 1;
    if (t.root) return -16;               /* a mount point */
    if (t.virtual_path) return -1;
    if (!t.fs) return 2;
    if (!t.rest[0]) return -16;
    if (readonly(t.fs) || readonly(t.m)) return -30;
    if (t.fs->dead) return -5;
    memset(victim, 0, sizeof(*victim)); t.fs->pins++;
    int error = t.fs->ops->unlink(t.fs, t.rest, directory, victim);
    if (!error) stamp(t.fs, victim, NULL);
    unpin(t.fs); return error;
}
int mnt_dispose_file(fat32_file_t* file) {
    if (!file->mount) return disk_dispose_file(file);
    struct mount* m = enter(file->mount); if (!m) return 0;   /* the filesystem is gone: nothing left to free */
    int error = m->ops->release ? m->ops->release(m, file) : 0;
    unpin(m); return error < 0 ? -1 : 0;
}
int mnt_remove_path(const char* path) {
    fat32_file_t victim;
    int r = unlink_in(path, -1, &victim);
    if (r == 1 || r == 2) { KPATH(full, -1); return disk_remove_path(root_place(path, full)); }
    if (r) return r == -2 ? -1 : r == -39 ? -3 : r == -16 ? -2 : -1;
    if (victim.detached) mnt_dispose_file(&victim);
    return 0;
}
int mnt_detach_path(const char* path, fat32_file_t* detached) {
    int r = unlink_in(path, -1, detached);
    if (r == 1 || r == 2) { KPATH(full, -12); int e = disk_detach_path(root_place(path, full), detached); if (!e) detached->mount = 0; return e; }
    return r;
}
int mnt_rename_path(const char* from, const char* to, bool no_replace, fat32_file_t* moved, fat32_file_t* replaced) {
    TARGET(a, -12); TARGET(b, -12); bool am = translate(from, &a), bm = translate(to, &b);
    if (!am && !bm) { int e = disk_rename_path(from, to, no_replace, moved, replaced); if (!e) { moved->mount = 0; replaced->mount = 0; } return e; }
    if ((am && a.root) || (bm && b.root)) return -16;   /* mount points */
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
    memset(moved, 0, sizeof(*moved)); memset(replaced, 0, sizeof(*replaced)); fa->pins++;
    int e = fa->ops->rename(fa, a.rest, b.rest, no_replace ? 1u : 0u, moved, replaced);
    if (!e) { stamp(fa, moved, NULL); if (replaced->ino || replaced->detached) stamp(fa, replaced, NULL); else replaced->native_ino = 0; }
    unpin(fa); return e;
}
int mnt_begin_download(const char* path, fat32_file_t* out) {
    if (mount_path(path)) return -1;    /* staged downloads target the root filesystem */
    int e = disk_begin_download(path, out); if (!e) out->mount = 0; return e;
}
int mnt_finish_download(fat32_file_t* file) { return file->mount ? -1 : disk_finish_download(file); }
int mnt_finish_symlink(fat32_file_t* file) { return file->mount ? -1 : disk_finish_symlink(file); }
int mnt_abort_download(fat32_file_t* file) { return file->mount ? -1 : disk_abort_download(file); }
static int setattr_file(fat32_file_t* file, const struct mount_attr* attr) {
    struct mount* m = enter(file->mount); if (!m) return -5;
    int e = readonly(m) ? -30 : !m->ops->setattr ? -1 : m->ops->setattr(m, file, attr);
    file->mount = m->id;   /* drivers rebuild handles (refresh): the mount id is the mount layer's */
    if (!e) file->native_ino = kernel_inode(m, file);
    unpin(m); return e;
}
static int64_t fat_time_ns(uint16_t date, uint16_t time) { return (int64_t)fat32_time_to_unix(date, time) * 1000000000LL; }
/* abi3b: FS_IOC_GETFLAGS / SETFLAGS of a file on a mounted ext4 volume or a tmpfs (as vfs.c disk_inode_flags for the root:
 * IMMUTABLE APPEND NODUMP NOATIME change, ext4 shows EXTENTS); other mounted filesystems keep no such flags: ENOTTY.
 * Owner or CAP_FOWNER; IMMUTABLE/APPEND changes need CAP_LINUX_IMMUTABLE. */
extern const struct mount_ops tmpfs_mount_ops, overlay_mount_ops;
int mnt_inode_flags(fat32_file_t* file, bool set, uint32_t* flags) {
    struct mount* m = mount_by_id(file->mount); bool memory = m && m->ops == &tmpfs_mount_ops;
    if (!m || (!memory && m->ops != &ext4_mount_ops)) return -25;
    if (mnt_refresh_file(file)) return -5;
    if (!set) { *flags = file->iflags & (0xF0U | 0x80000U); return 0; }
    if (memory && (*flags & ~(0xF0U | 0x80000U))) return -95;   /* (Linux shmem_fileattr_set) */
    if (mount_current_uid() != file->uid && !capable_on(file, CAP_FOWNER)) return -1;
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
    int error = mask ? mode_check(m, file, mask, !effective_ids) : 0;
    if (error || !mask || !(m->ops->flags & MOUNT_FUSE) || (m->fsflags & MOUNT_F_DEFAULT_PERMISSIONS)) return error;
    if (!(m = enter(file->mount))) return -107;
    error = fuse_access(m, file, mask, !effective_ids); unpin(m); return error;   /* mode_check left it to the daemon */
}
int mnt_may_search(const char* directory) {
    struct mount* m = mounts ? mount_find(directory, NULL) : NULL;
    if (!m || m->virtual_mount) return disk_may_search(directory);
    if (!m->ops) { KPATH(full, -12); return disk_may_search(root_place(directory, full)); }   /* binds of root directories: their real path */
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
/* A name belongs to the filesystem its directory is in, also when something is mounted on it (Android's init binds
 * /linkerconfig/bootstrap onto /linkerconfig, then writes /linkerconfig/<apex>/ld.config.txt). Returns that directory in
 * `dir` with its filesystem pinned in *fs, or *fs = NULL and the name's path on the root filesystem in `full`. */
static bool entry_path(const struct mount* m, const char* path, char* out) {   /* path, which m covers, below m's filesystem's root (at most FAT32_PATH_MAX - 2 characters) */
    const char* rest = path + m->path_length; while (*rest == '/') rest++;
    unsigned n = strlen(m->subdir);
    if (n + strlen(rest) + 3 > FAT32_PATH_MAX) return false;
    strcpy(out, m->subdir);
    if (*rest) { if (n && out[n - 1] != '/') strcat(out, "/"); strcat(out, rest); }
    return true;
}
static struct mount* name_entry(const char* path) {   /* the entry that covers a name's directory; NULL: the root filesystem */
    struct mount* m = mount_find(path, NULL); unsigned length = strlen(path);
    while (m && m->path_length == length) m = m->above == &m->home->root ? NULL : m->above;
    return m;
}
static int name_directory(const char* path, struct mount** fs, bool* read_only, fat32_file_t* dir, char* full) {
    struct mount* m = name_entry(path); *fs = NULL; *read_only = false; strcpy(full, path);
    if (!m || m->virtual_mount) return 0;
    KPATH(inner, -12);
    if (!m->ops) { *read_only = readonly(m); if (!entry_path(m, path, inner)) return -36; strcpy(full, "/"); strcat(full, inner); return 0; }
    struct mount* sb = mount_superblock(m); parent_of(path, full);   /* (full: only used for names on the root filesystem) */
    if (!entry_path(m, full, inner)) return -36;
    *read_only = readonly(m); sb->pins++;
    int error = fs_lookup(sb, inner, NULL, dir);
    if (!error && !dir->is_dir) error = -20;
    if (error) { unpin(sb); return error == -20 || error == -107 ? error : -2; }
    *fs = sb; return 0;
}
/* kernel.c: the FAT32 root's access rules go by path (root services' private folders, the desktop user's own ones). What
 * is reached through a bind of a root directory is judged by its place on the root filesystem: a user namespace's bind
 * of /var/lib or /etc opens nothing, Aurora's /run/user/1000 bound into Android's container stays the user's. The rules
 * look at the beginning only: size - 1 characters of it, so no path buffer is needed that could be missing. */
static unsigned put(char* out, unsigned n, unsigned size, const char* text) { while (*text && n < size - 1) out[n++] = *text++; out[n] = 0; return n; }
const char* mount_source_head(const char* path, char* buffer, unsigned size) {
    const char* rest = NULL; struct mount* m = mounts ? mount_find(path, &rest) : NULL;
    if (!m || m->ops) return path;
    unsigned n = put(buffer, put(buffer, 0, size, "/"), size, m->subdir);
    if (rest[0] && n > 1) n = put(buffer, n, size, "/");
    put(buffer, n, size, rest); return buffer;
}
/* vfs.c, kernel.c: a new name (link, mknod, O_TMPFILE) below a bind of a root directory is made at its source */
int mount_root_name(char* path) {
    struct mount* m = name_entry(path);
    if (!m || m->ops) return 0;
    if (readonly(m)) return -30;
    KPATH(inner, -12); if (!entry_path(m, path, inner)) return -36;
    strcpy(path, "/"); strcat(path, inner); return 0;
}
static int name_access(const char* path, const fat32_file_t* victim, bool deleting) {
    struct mount* fs; bool read_only; fat32_file_t dir; KPATH(full, -12);
    int error = name_directory(path, &fs, &read_only, &dir, full); if (error) return error;
    if (!fs) return read_only ? -30 : deleting ? disk_delete_access(full, victim) : disk_parent_access(full);
    error = read_only || readonly(fs) ? -30 : mode_check(fs, &dir, DISK_MAY_WRITE | DISK_MAY_EXEC, false);
    if (!error && deleting && victim && (fs->ops->flags & MOUNT_POSIX) && (dir.mode & S_ISVTX)) {
        uint32_t uid = mount_current_uid();
        if (uid != victim->uid && uid != dir.uid && !capable_on(victim, CAP_FOWNER)) error = -1;
    }
    unpin(fs); return error;
}
int mnt_parent_access(const char* path) { return name_access(path, NULL, false); }
int mnt_delete_access(const char* path, const fat32_file_t* victim) {
    if (victim && (victim->iflags & 0x30U)) return -1;   /* abi3b: immutable / append-only (kernel.c's disk_delete_access is this) */
    return name_access(path, victim, true);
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
    if ((file->mode & S_IFMT) != S_IFREG || ((m->ops->flags & MOUNT_FUSE) && !(file->mode & 0111))) return -13;   /* (Linux fuse_permission) */
    int error = mode_check(m, file, DISK_MAY_EXEC, false); return error ? error : mnt_open_file(file, 0);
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
    struct mount* m = mount_by_id(file->mount); uint64_t dev = m ? m->dev_number : 0;
    fat32_file_t now = *file;
    if (cache) memory_file_retain(cache);   /* the refresh may wait for a FUSE daemon while the file's last user closes it */
    if (m && !m->dead && !now.detached) mnt_refresh_file(&now);
    memset(st, 0, sizeof(*st));
    st->dev = dev; st->ino = mount_identity(&now); st->nlink = now.detached ? 0 : now.nlink ? now.nlink : 1;
    st->mode = now.mode; st->uid = credentials_visible_id(now.uid, false); st->gid = credentials_visible_id(now.gid, true);
    st->rdev = now.rdev; st->size = (int64_t)now.size; st->block_size = 4096; st->blocks = (int64_t)now.blocks;
    int64_t mtime = now.mtime, ctime = now.ctime;
    if (cache) {
        st->size = (int64_t)cache->size;
        if (cache->dirty_pages || cache->metadata_dirty || cache->disk.detached) { mtime = (int64_t)cache->changed; if ((int64_t)cache->changed > ctime) ctime = (int64_t)cache->changed; }
        if ((int64_t)(cache->pages * 8) > st->blocks && cache->disk.detached) st->blocks = (int64_t)(cache->pages * 8);
        memory_file_release(cache);
    }
    st->atime = now.atime / 1000000000LL; st->atime_ns = (uint64_t)(now.atime % 1000000000LL);
    st->mtime = mtime / 1000000000LL; st->mtime_ns = (uint64_t)(mtime % 1000000000LL);
    st->ctime = ctime / 1000000000LL; st->ctime_ns = (uint64_t)(ctime % 1000000000LL);
    return true;
}
int mnt_seek_data(fat32_file_t* file, struct memory_file* cache, uint64_t offset, bool hole, uint64_t* result) {
    if (!file->mount) return disk_seek_data(file, cache, offset, hole, result);
    {   /* abi3b: tmpfs: the data pages are the cache, so holes and punched pages show (LTP fallocate04/05) */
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
static int sync_all(void) {   /* a sync sleeps: the next filesystem is looked for by its id, and an unmount waits (syncers) */
    int result = 0;
    for (unsigned last = 0;;) {
        struct mount* next = NULL;
        FOR_ALL_MOUNTS(m) if (m->id > last && m->ops && !m->bound && m->ops->sync && (!next || m->id < next->id)) next = m;
        for (struct mount* m = orphans; m; m = m->next) if (m->id > last && m->ops->sync && (!next || m->id < next->id)) next = m;
        if (!next) return result;
        last = next->id; next->syncers++;
        if (sync_mount(next) < 0) result = -5;
        next->syncers--;
    }
}
int mnt_sync(void) { int result = disk_sync(); return sync_all() ? -5 : result; }
void mnt_writeback_complete(bool all, bool wrote) {
    disk_writeback_complete(all, wrote);
    if (all) sync_all();
}
__attribute__((weak)) const struct mount_ops ext4_mount_ops = {0};   /* ext4_mount.c (games round): the real one */
__attribute__((weak)) void ext4_mount_poll(void) {}
__attribute__((weak)) uint64_t ext4_mount_next_event(uint64_t now) { (void)now; return ~0ULL; }
void mnt_commit_poll(void) { disk_commit_poll(); ext4_mount_poll(); }
uint64_t mnt_commit_next_event(uint64_t now) { uint64_t root = disk_commit_next_event(now), other = ext4_mount_next_event(now); return root < other ? root : other; }
static void unmount_from(struct mnt_namespace* ns, struct mount* m, bool force);
static void sb_teardown(struct mount* sb, bool force);
static bool stopping;
bool mount_write_through(const fat32_file_t* file) {
    struct mount* m = file->mount ? mount_by_id(file->mount) : NULL;
    return m && !m->dead && m->ops && ((m->ops->flags & MOUNT_FUSE) || (m->flags & MS_SYNCHRONOUS));
}
/* Its reads and writes wait for a FUSE daemon, and every other task runs meanwhile (a disk wait keeps files as they are: blockio.c). */
bool mount_waits_for_daemon(const fat32_file_t* file) {
    struct mount* m = file->mount ? mount_by_id(file->mount) : NULL; return m && m->ops && (m->ops->flags & MOUNT_FUSE);
}
bool fuse_silent(const struct mount* m);
bool mount_daemon_silent(unsigned id) {   /* it let work on everybody's behalf wait for too long (DAEMON_PATIENCE), and has not answered anything since */
    struct mount* m = mount_by_id(id); return m && !m->dead && m->ops && (m->ops->flags & MOUNT_FUSE) && fuse_silent(m);
}
bool mount_daemon_gone(unsigned id) { struct mount* m = mount_by_id(id); return !m || m->dead || !m->sb; }   /* nothing can be written there any more */
void mnt_shutdown(void) {
    /* FUSE daemons cannot be waited for while the machine stops: their mounts go dead first (no requests) */
    FOR_ALL_MOUNTS(m) if (m->ops && (m->ops->flags & MOUNT_FUSE)) m->dead = true;
    for (struct mount* m = orphans; m; m = m->next) if (m->ops->flags & MOUNT_FUSE) m->dead = true;
    memory_file_writeback(true, 0, ~0ULL);
    stopping = true;
    for (struct mnt_namespace* ns = all_namespaces; ns; ns = ns->next_ns)   /* other namespaces' copies first, the initial one last */
        while (ns->tail != &ns->root) unmount_from(ns, ns->tail, true);     /* newest first: children before their parents */
    for (struct mount* m = orphans; m;) if (m->sb_users || m->dying) m = m->next; else { sb_teardown(m, true); m = orphans; }   /* (an overlay lets go of its layers; one that a task is unmounting right now stays that task's) */
    sync_all();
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
void fuse_abort(struct mount* m);   /* fuse.c */
static const struct mount_ops* const types[] = {&vfat_mount_ops, &exfat_mount_ops, &iso9660_mount_ops, &fuse_mount_ops, &fuseblk_mount_ops, &tmpfs_mount_ops, &overlay_mount_ops};
static const struct mount_ops* type_named(const char* name) {
    if (!strcmp(name, "msdos") || !strcmp(name, "fat")) name = "vfat";
    if (!strncmp(name, "fuse.", 5)) name = "fuse";
    if (!strncmp(name, "fuseblk.", 8)) name = "fuseblk";
    if (!strcmp(name, "ext4") && ext4_mount_ops.mount) return &ext4_mount_ops;   /* ext4_mount.c: an ext4 volume beside the root */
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
static bool user_media_target(const char* path, char* parent_out) {
    static const char* const roots[2] = {"/media/" DESKTOP_USER "/", "/run/media/" DESKTOP_USER "/"};
    for (unsigned i = 0; i < 2; i++) {
        unsigned n = strlen(roots[i]);
        if (!strncmp(path, roots[i], n) && path[n] && !s_strchr(path + n, '/') && strcmp(path + n, ".") && strcmp(path + n, "..")) { strncpy(parent_out, roots[i], FAT32_PATH_MAX); parent_out[n - 1] = 0; return true; }
    }
    return false;
}
/* The mount point of a FUSE mount is found through the directory above it. To look at it would ask its daemon, and that one
 * may be dead or silent: umount(2) is what remains to be done then (Linux: LOOKUP_MOUNTPOINT). */
static bool daemon_mount_point(char* path) {
    KPATH(at, false); struct open_file* bound = NULL; const char* rest = NULL;
    unsigned end = strlen(path); while (end > 1 && path[end - 1] == '/') end--;
    unsigned start = end; while (start && path[start - 1] != '/') start--;
    memcpy(at, path, start); at[start] = 0; if (!start) strcpy(at, ".");
    if (kernel_path_at((uint64_t)-100, at, true, &bound) || strlen(at) + 1 + end - start >= FAT32_PATH_MAX) return false;
    if (at[1]) strcat(at, "/");
    unsigned n = strlen(at); memcpy(at + n, path + start, end - start); at[n + end - start] = 0;
    struct mount* m = mount_find(at, &rest); if (m && m->bound) m = m->bound;
    if (!m || rest[0] || !m->ops || !(m->ops->flags & MOUNT_FUSE)) return false;
    strcpy(path, at); return true;
}
static int ensure_directory(const char* path) {   /* kernel-created mount points (udisks style) */
    fat32_file_t f;
    if (mnt_lookup(path, &f)) return f.is_dir ? 0 : -20;
    KPATH(parent, -12); parent_of(path, parent);
    if (strcmp(parent, "/")) { int e = ensure_directory(parent); if (e) return e; }
    int e = mnt_create_node(path, S_IFDIR | 0755, 0, NULL, &f);
    if (!e && !f.mount) disk_file_touch(&f);
    return e;
}
static uint64_t new_anonymous_dev(void) { return storage_linux_dev(0, anonymous_minor++); }
static void options_text(const struct mount* m, char* out, unsigned capacity, bool super) {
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
/* ---- entries ---- */
#define LOCKABLE (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC)
#define ATIME_MODES (MS_NOATIME | MS_RELATIME | MS_STRICTATIME)
#define COPIED_FLAGS (LOCKABLE | ATIME_MODES | MS_NODIRATIME | MS_NOSYMFOLLOW)
static struct mount* new_entry(void) {
    struct mount* m = (void*)arena_alloc(sizeof(*m)); if (!m) return NULL;
    memset(m, 0, sizeof(*m)); m->id = new_id(); m->owner = ~0U; return m;
}
void proc_pin_retain(uint32_t pin); void proc_pin_release(uint32_t pin); uint32_t proc_pin_namespace(const char* path, char* out);   /* proc.c */
static void entry_free(struct mount* m) {
    if (id_cache[m->id & 255] == m) id_cache[m->id & 255] = NULL;
    if (m->pid_view) pid_namespace_release(m->pid_view);   /* Linux: the procfs instance's pid namespace */
    proc_pin_release(m->ns_pin);
    if (m->file_pin) memory_file_release(m->file_pin);
    if (m->part) { if (m->part->holders) m->part->holders--; block_put(m->part->dev); }
    arena_free((uint64_t)m, sizeof(*m));
}
/* A new entry showing the same thing as `from`: a bind of its root, a propagated copy, a copy for another namespace. */
static struct mount* clone_entry(const struct mount* from) {
    struct mount* c = (void*)arena_alloc(sizeof(*c)); if (!c) return NULL;
    *c = *from; c->id = new_id(); c->next = c->prev = c->above = c->work = c->twin = NULL; c->home = NULL; c->part = NULL;
    c->moving = c->marked = c->detached = c->created_dir = c->frozen = false; c->sb_users = c->pins = c->syncers = 0;
    if (from->ops && !from->bound && !from->virtual_mount) { c->bound = (struct mount*)from; c->subdir[0] = 0; c->sb = NULL; }
    if (c->bound) c->bound->sb_users++;
    if (c->pid_view) pid_namespace_retain(c->pid_view);
    proc_pin_retain(c->ns_pin);
    if (c->file_pin) memory_file_retain(c->file_pin);
    return c;
}
static void link_before(struct mnt_namespace* ns, struct mount* m, struct mount* next) {   /* next: NULL = at the end */
    m->home = ns; m->next = next; m->prev = next ? next->prev : ns->tail; m->prev->next = m;
    if (next) next->prev = m; else ns->tail = m;
    ns->total++; all_entries++; if (m->virtual_mount) ns->virtual_count++;
    touch_namespace(ns);
}
static void unlink_entry(struct mount* m) {
    struct mnt_namespace* ns = m->home;
    m->prev->next = m->next; if (m->next) m->next->prev = m->prev; else ns->tail = m->prev;
    ns->total--; all_entries--; if (m->virtual_mount) ns->virtual_count--;
    if (m->detached) leaving--; else touch_namespace(ns);   /* (leave has told) */
    if (ns->pivoted == m) ns->pivoted = NULL;
    if (ns->rooted == m) ns->rooted = NULL;
    m->next = m->prev = NULL; m->home = NULL;
}
static void leave(struct mount* m) { if (!m->detached) { m->detached = true; leaving++; touch_namespace(m->home); } }   /* reap_detached takes it out */
/* The last member of a peer group is gone: what received from the group now receives from its master. */
static void leave_group(struct mount* m) {
    unsigned group = m->group; bool slaves = false; m->group = 0;
    if (!group) return;
    FOR_ALL_NODES(x) if (x != m) { if (x->group == group) return; if (x->master == group) slaves = true; }
    if (slaves) FOR_ALL_NODES(x) if (x->master == group) x->master = m->master;
}

/* ---- superblocks ---- */
static bool has_backing(const struct mount* sb) { return sb->part || (sb->ops->flags & MOUNT_FUSE); }   /* else (tmpfs, overlay) write-back has nothing to do */
static bool sb_busy(const struct mount* sb) { return sb->pins || kernel_mount_busy(sb->id); }
static bool sb_unused(const struct mount* sb) { return !sb->sb_users && !sb->dying && !sb_busy(sb); }   /* (of an orphan) */
static bool has_daemon(const struct mount* sb) { return !sb->dead && (sb->ops->flags & MOUNT_FUSE); }
/* Everything written to a filesystem goes out: the files of a FUSE mount are written outside the page cache's own pass, as
 * their daemon answers when it likes (shmem.c daemon_sync). The caller keeps sb (pins, dying). */
static bool write_out(struct mount* sb) {   /* false: killed while it waited for the daemon */
    if ((sb->ops->flags & MOUNT_FUSE) && memory_file_sync_daemons(sb->id, 0, true) == -4) return false;
    memory_file_writeback(true, 0, ~0ULL); return true;
}
/* An orphan with no entry left and no open file, mapping or working directory on it: the driver instance goes. It stays
 * on the list meanwhile, so that the write-back of its files finds it by id. */
static void sb_teardown(struct mount* sb, bool force) {
    sb->dying = true;
    if (!sb->dead && has_backing(sb) && !mount_daemon_silent(sb->id)) write_out(sb);
    while (sb->syncers && may_wait()) kernel_io_sleep(&thaw_channel, native_clock_ns() + 1000000ULL);
    memory_file_forget_mount(sb->id);
    if (sb->ops->unmount) sb->ops->unmount(sb, force || sb->dead);
    sb->dead = true;   /* the driver's state is gone: whoever still finds it by id gets EIO */
    for (struct mount** link = &orphans; *link; link = &(*link)->next) if (*link == sb) { *link = sb->next; break; }
    entry_free(sb);
}
static void sb_put(struct mount* sb, bool force) {   /* an entry using sb went away */
    if (!sb->sb_users) { if (stopping) return; panic("mount superblock reference underflow"); }
    if (--sb->sb_users || !sb->orphan || sb->dying) return;   /* (not an orphan: its own entry is still attached) */
    if (sb_busy(sb) && !force) return;                        /* reap looks again */
    if (has_daemon(sb) && !force) { native_daemon_flush(true); return; }   /* the flusher's (mount_reap_daemons), or the umount's that waits for it */
    sb_teardown(sb, force);
}
static void entry_drop(struct mount* m) {   /* a copy that was never attached */
    struct mount* sb = m->bound; entry_free(m); if (sb) sb_put(sb, false);
}
/* Remove an entry from its namespace: a bind or copy drops its superblock reference; a superblock's own entry stays
 * alive as an orphan while copies elsewhere or open files use it. */
static void unmount_from(struct mnt_namespace* ns, struct mount* m, bool force) {
    struct mount* sb = m->virtual_mount || !m->ops ? NULL : mount_superblock(m);
    bool created = m->created_dir && ns == &init_mntns && mntns_now() == ns;
    char* path __attribute__((cleanup(kpath_cleanup))) = created ? kpath_alloc() : NULL;   /* (without memory that directory stays behind) */
    if (path) strcpy(path, m->path);
    if (sb == m || (ns == &init_mntns && !m->virtual_mount)) { vga_print("[64] MOUNT unmounted "); vga_print(m->path); vga_print("\n"); }
    bool collect = m->file_pin && m->file_pin->disk.detached && m->file_pin->references == 2;   /* inode and last bind */
    unlink_entry(m); leave_group(m); m->master = 0;
    if (sb == m) { m->orphan = true; m->next = orphans; orphans = m; } else entry_free(m);
    if (sb) sb_put(sb, force);
    if (collect && !stopping) disk_orphan_collect();   /* only after the mount has left: collection may sleep */
    fat32_file_t gone;
    if (path && !mount_path(path) && !mnt_detach_path(path, &gone) && gone.detached) mnt_dispose_file(&gone);   /* udisks-style mount point under /media/<user> */
}
/* Entries that left (umount, propagated umounts), superblocks whose last user was busy. Whoever mounts or unmounts something
 * comes by here and does not wait for the FUSE daemons of others: a superblock with a living one is the flusher's, except
 * `own`, which the caller unmounts and waits for (0: none). */
static void reap(unsigned own) {
    bool daemons = false;
    for (bool again = true; again;) {   /* releasing one sleeps: the lists are read again after each */
        again = daemons = false;
        for (struct mnt_namespace* ns = leaving ? all_namespaces : NULL; ns && !again; ns = ns->next_ns)
            for (struct mount* m = ns->tail; m != &ns->root; m = m->prev)   /* children first */
                if (m->detached && (!m->created_dir || ns == mntns_now())) { unmount_from(ns, m, false); again = true; break; }
        for (struct mount* sb = again ? NULL : orphans; sb; sb = sb->next) {
            if (sb->id == own && sb->dying && may_wait() && !task_exiting() && !signals_fatal_pending()) {   /* the flusher was faster */
                kernel_io_sleep(&thaw_channel, native_clock_ns() + 1000000ULL); again = true; break;
            }
            if (!sb_unused(sb)) continue;
            if (sb->id != own && has_daemon(sb)) { daemons = true; continue; }
            sb_teardown(sb, false); again = true; break;
        }
    }
    if (daemons) native_daemon_flush(true);
}
static void reap_detached(void) { reap(0); }
/* In the kernel thread flush-fuse. A daemon that does not answer loses what was not written, one that is still writing is
 * looked at again. */
void mount_reap_daemons(void) {
    uint64_t patience = task_set_daemon_patience(DAEMON_PATIENCE);
    for (unsigned last = 0;;) {
        struct mount* sb = NULL;
        for (struct mount* c = orphans; c; c = c->next) if (c->id > last && (!sb || c->id < sb->id) && has_daemon(c) && sb_unused(c)) sb = c;
        if (!sb) break;
        last = sb->id; sb->dying = true; task_set_daemon_until(native_clock_ns() + DAEMON_PATIENCE);
        if (memory_file_sync_daemons(last, 0, true) == -110 && !sb->dead && !mount_daemon_silent(last)) sb->dying = false;
        else { task_set_daemon_until(native_clock_ns() + DAEMON_PATIENCE); sb_teardown(sb, false); }   /* (as long again for the answers to its RELEASEs) */
        task_set_daemon_until(0);
    }
    task_set_daemon_patience(patience);
}
void mount_reap(void) { reap_detached(); }
struct pid_namespace* mount_proc_view(const char* path) {   /* the pid namespace a mounted proc shows; NULL: the initial one (the kernel's own numbering) */
    if (!mntns_now()->virtual_count || !path || path[0] != '/') return NULL;
    struct mount* m = mount_find(path, NULL);
    return m && m->virtual_mount ? m->pid_view : NULL;
}

/* ---- trees and propagation ---- */
static bool joins(const char* base, const char* tail) { while (*tail == '/') tail++; return strlen(base) + 1 + strlen(tail) < FAT32_PATH_MAX; }
static bool join(char* out, const char* base, const char* tail) {   /* tail: "" or "a/b", with or without a leading slash */
    if (!joins(base, tail)) return false;
    while (*tail == '/') tail++;
    if (out != base) strcpy(out, base);
    if (*tail) { if (strcmp(base, "/")) strcat(out, "/"); strcat(out, tail); }
    return true;
}
/* top and everything mounted below it, in list order, linked through work (and twin backwards) and marked `moving`. */
static unsigned tree_of(struct mount* top) {
    struct mount* last = top; unsigned count = 1; top->moving = true; top->work = top->twin = NULL; top->order = 0;
    for (struct mount* c = top->next; c; c = c->next) if (!c->detached && c->above->moving) { c->moving = true; c->work = NULL; c->twin = last; c->order = count++; last->work = c; last = c; }
    return count;
}
static void tree_done(struct mount* top) { for (struct mount* m = top; m; m = m->work) m->moving = false; }
static bool below(const struct mount* m, const struct mount* top) { for (; m; m = m->above) if (m == top) return true; return false; }   /* top itself too */
static const struct mount* shown_fs(const struct mount* m) { return m->virtual_mount || !m->ops ? NULL : m->bound ? m->bound : m; }
static bool same_view(const struct mount* a, const struct mount* b) {
    return a->virtual_mount == b->virtual_mount && shown_fs(a) == shown_fs(b) && a->pid_view == b->pid_view;
}
/* Where entry m shows the place `inner` of the filesystem it has in common with another entry; false: outside its part. */
static bool place_in(const struct mount* m, const char* inner, char* path) {
    unsigned n = strlen(m->subdir);
    return !strncmp(inner, m->subdir, n) && (!n || !inner[n] || inner[n] == '/') && join(path, m->path, inner + n);
}
/* The initial root's group is one-way (slaves receive, nothing joins it) until a program makes "/" shared itself. */
static bool peers(const struct mount* m) { return m->group && (m->group != HOST_GROUP || host_shared); }
/* The peer groups a mount or unmount on `parent` reaches: its own, then (through `from`) the groups that are slaves of
 * those. `base`: numbers for the new entries' groups, one per entry of the tree. */
struct reach { unsigned group, from, base; };
static struct reach* reach_from(const struct mount* parent, unsigned entries, unsigned* count, unsigned* capacity) {
    *capacity = 1; FOR_ALL_NODES(x) if (x->group && x->master) ++*capacity;
    struct reach* r = kalloc(*capacity * sizeof(*r)); if (!r) return NULL;
    r[0] = (struct reach){parent->group, 0, next_group}; next_group += entries; *count = 1;
    for (unsigned at = 0; at < *count; at++) FOR_ALL_NODES(x) {
        if (!x->group || x->master != r[at].group || x->detached) continue;
        bool known = false; for (unsigned i = 0; i < *count; i++) if (r[i].group == x->group) known = true;
        if (!known) { r[*count] = (struct reach){x->group, at, next_group}; next_group += entries; ++*count; }
    }
    return r;
}
static int reached(const struct reach* r, unsigned count, const struct mount* m) {   /* by which group m receives; -1: not */
    unsigned group = m->group ? m->group : m->master;
    if (group) for (unsigned i = 0; i < count; i++) if (r[i].group == group) return (int)i;
    return -1;
}
/* A copy of the tree at `path` on the receiver m. `tail_at`: where the paths below the tree's top start. Returns NULL
 * without memory; *skipped when m cannot take it. */
static struct mount* tree_copy(struct mount* top, unsigned tail_at, struct mount* m, const char* path, const struct reach* r, unsigned at, bool lock) {
    struct mount *first = NULL, *last = NULL;
    for (struct mount* t = top; t; t = t->work) {
        t->twin = NULL;
        if (t->unbindable || (t != top && !t->above->twin)) continue;   /* (and what is below an unbindable one) */
        const char* tail = t == top ? "" : t->path + tail_at; if (!joins(path, tail)) continue;
        struct mount* c = clone_entry(t);
        if (!c) { while (first) { struct mount* next = first->work; entry_drop(first); first = next; } return NULL; }
        join(c->path, path, tail); set_path(c, c->path); c->home = m->home; c->above = t == top ? m : t->above->twin;
        unsigned own = t->group ? t->group : r[0].group == HOST_GROUP && !host_shared ? 0 : r[0].base + t->order;
#define GROUP_AT(k) ((k) ? r[k].base + t->order : own)   /* the group t's copies on the members of the k-th group form */
        if (!m->group) { c->group = 0; c->master = GROUP_AT(at); }
        else { c->group = GROUP_AT(at); if (at) c->master = GROUP_AT(r[at].from); }
#undef GROUP_AT
        c->locked = lock && t != top; if (lock) c->lock_flags |= t->flags & LOCKABLE;
        t->twin = c; if (last) last->work = c; else first = c;
        last = c;
    }
    return first;
}
/* The entry on top of m at the same place, in m's work chain: m itself when nothing in it covers m. */
static struct mount* topmost(struct mount* m) {
    struct mount* high = m; for (struct mount* t = m->work; t; t = t->work) if (t->above == high && !strcmp(t->path, high->path)) high = t;
    return high;
}
/* Mount a tree (work chain, parents first; its paths start with top's path) at target in the caller's namespace, and
 * its copies wherever that place propagates to. `over`: the entry at target that stays on top of it (MOVE_MOUNT_BENEATH),
 * NULL: the tree covers what is there. Nothing changes when it fails. */
static int graft(struct mount* top, const char* target, struct mount* over) {
    struct mnt_namespace* ns = mntns_now(); struct mount *parent = over ? over->above : find_in(ns, target), *copies = NULL;
    unsigned count = 0, groups = 0, capacity = 0, tail_at = top->path_length == 1 ? 0 : top->path_length; KPATH(inner, -12); KPATH(path, -12);
    bool attached = top->home != NULL; int error = 0; struct reach* r = NULL;
    for (struct mount* t = top; t; t = t->work) { t->order = count++; if (!joins(target, t == top ? "" : t->path + tail_at)) return -36; }
    if (!attached && (all_entries + count > MAX_MOUNTS || ns->total + count > MAX_NAMESPACE_MOUNTS)) return -28;
    if (parent->group && !top->unbindable && entry_path(parent, target, inner)) {
        unsigned made = attached ? 0 : count;
        if (!(r = reach_from(parent, count, &groups, &capacity))) return -12;
        FOR_ALL_NODES(m) {
            int at = m == parent || m->moving || m->detached || error ? -1 : reached(r, groups, m);
            if (at < 0 || !same_view(m, parent) || !place_in(m, inner, path) || m->home->total + count > MAX_NAMESPACE_MOUNTS) continue;
            if (all_entries + made + count > MAX_MOUNTS) { error = -28; continue; }
            struct mount* c = tree_copy(top, tail_at, m, path, r, (unsigned)at, m->home->owner != ns->owner);
            if (!c) { error = -12; continue; }
            c->next = copies; copies = c; made += count;
        }
        if (error) {
            while (copies) { struct mount* next = copies->next; for (struct mount *c = copies, *w; c; c = w) { w = c->work; entry_drop(c); } copies = next; }
            kfree(r, capacity * sizeof(*r)); return error;
        }
    }
    for (struct mount* t = top; t; t = t->work) {   /* from here nothing fails */
        if (attached) unlink_entry(t);
        if (join(path, target, t == top ? "" : t->path + tail_at)) set_path(t, path);
        if (r && !t->group && peers(parent)) t->group = r[0].base + t->order;
        link_before(ns, t, over); t->moving = false;
    }
    top->above = parent; if (over) over->above = topmost(top);
    while (copies) {
        struct mount *c = copies, *covered = NULL; copies = c->next;
        for (struct mount* m = c->above->next; m && !covered; m = m->next) if (m->above == c->above && !m->detached && m->path_length == c->path_length && !strcmp(m->path, c->path)) covered = m;
        for (struct mount* t = c; t; t = t->work) link_before(t->home, t, covered);
        if (covered) covered->above = topmost(c);   /* what stands there already stays on top (Linux: beneath) */
    }
    if (r) kfree(r, capacity * sizeof(*r));
    return 0;
}
/* The copies on the peers and slaves of its parents that leave with a tree being unmounted (umount(2) propagates as
 * mount(2) does): the same filesystem at the same place, with nothing else mounted below it. They are marked; a locked one
 * only goes along with its parent. Returns their number. */
static int mark_copies(struct mount* top) {
    struct mount* last = top; int marked = 0; while (last->work) last = last->work;
    KPATH(inner, -12); KPATH(path, -12);
    for (struct mount* t = last; t; t = t->twin) {   /* children first */
        struct mount* parent = t->above; unsigned groups, capacity;
        if (!parent || !parent->group || !entry_path(parent, t->path, inner)) continue;
        struct reach* r = reach_from(parent, 0, &groups, &capacity); if (!r) return -12;
        FOR_ALL_NODES(m) {
            if (m == parent || m->moving || m->detached || reached(r, groups, m) < 0 || !same_view(m, parent) || !place_in(m, inner, path)) continue;
            struct mount* c = m->next; unsigned length = strlen(path);
            while (c && (c->above != m || c->detached || c->marked || c->path_length != length || strcmp(c->path, path))) c = c->next;
            if (!c || c->moving || !same_view(c, t) || strcmp(c->subdir, t->subdir)) continue;
            bool kept = false;
            for (struct mount* k = c->next; k; k = k->next) if (k->above == c && !k->detached && !k->marked && !k->moving && k->path_length != length) kept = true;
            if (!kept) { c->marked = true; marked++; }
        }
        kfree(r, capacity * sizeof(*r));
    }
    if (marked) FOR_ALL_MOUNTS(m) if (m->marked && m->locked && !m->above->marked) { m->marked = false; marked--; }
    return marked;
}
static void copies_leave(bool leaving_too) {   /* the marked copies leave (or stay, when the unmount is refused) */
    if (leaving_too) FOR_ALL_MOUNTS(m) if (!m->marked && !m->detached) while (m->above->marked) m->above = m->above->above;   /* what stood on top of one */
    FOR_ALL_MOUNTS(m) if (m->marked) { m->marked = false; if (leaving_too) leave(m); }
}
static bool user_may_mount_block(struct block_partition* part, const char* target, uint64_t flags, char* parent) {
    /* desk3b: no more - the desktop user mounts removable media through the root disk service nexus-diskd (polkit
     * "filesystem-mount"), so mount(2) of a block device needs CAP_SYS_ADMIN as on Linux. mount.allow_user_block=1
     * (boot option) restores the old desktop-user rule for disks without the service. */
    bool boot_option(const char* word);
    static int allowed = -1; if (allowed < 0) allowed = boot_option("mount.allow_user_block=1") ? 1 : 0;
    if (!allowed) return false;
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
/* Linux mnt_already_visible: a new proc or sysfs in a user namespace must not show what a container hides. One that is
 * there already has to be whole: nothing locked over it but at the places made for mounting, not locked read-only. */
static bool fully_visible(const char* root, uint64_t flags) {
    static const char* const places[] = {"/fs/cgroup", "/fs/pstore", "/fs/bpf", "/fs/fuse/connections", "/fs/selinux", "/kernel/debug", "/kernel/tracing",
        "/kernel/security", "/kernel/config", "/firmware/efi/efivars", "/sys/fs/binfmt_misc", "/fs/nfsd"};
    for (struct mount* m = mounts; m; m = m->next) {
        if (m->detached || !m->virtual_mount || strcmp(m->subdir, root) || (m->lock_flags & ~flags & MS_RDONLY)) continue;
        bool whole = true;
        for (struct mount* c = m->next; c && whole; c = c->next) {
            if (c->detached || c->above != m || !c->locked) continue;
            whole = false;
            for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) if (!strcmp(c->path + m->path_length, places[i])) whole = true;
        }
        if (whole) return true;
    }
    return false;
}
static int mount_virtual(const char* source, const char* target, const char* type, uint64_t flags, char* data) {
    const char* root = virtual_root(type); KPATH(view, -12);
    if (mntns_now()->owner && (!strcmp(type, "proc") || !strcmp(type, "sysfs")) && !fully_visible(root, flags)) return -1;
    if (!strcmp(type, "cgroup2")) {
        strcpy(view, "/sys/fs/cgroup"); char tail[1024]; int n = cgroup_ns_root_path(tail, sizeof(tail));
        if (n < 0) return n;
        if (strcmp(tail, "/")) { if (strlen(view) + strlen(tail) >= FAT32_PATH_MAX) return -36; strcat(view, tail); }
    } else strcpy(view, root);
    int e = virtual_options(type, data); if (e) return e;
    struct mount* m = new_entry(); if (!m) return -12;
    m->ops = &virtual_ops; m->virtual_mount = true; strcpy(m->subdir, view);
    m->flags = flags & ~(MS_REMOUNT | MS_BIND | MS_MOVE | MS_REC | MS_SILENT | MS_PROPAGATION | MS_KERNMOUNT);
    if (in_user_namespace_mount() && strcmp(type, "devpts")) m->flags |= MS_NODEV;
    strncpy(m->type, type, sizeof(m->type) - 1); strncpy(m->source, source && source[0] ? source : type, sizeof(m->source) - 1);
    strncpy(m->options, data, sizeof(m->options) - 1);
    m->dev_number = !strcmp(type, "proc") ? 7 : !strcmp(type, "sysfs") ? 12 : !strcmp(type, "devpts") ? 11 : !strcmp(type, "cgroup2") ? CGROUP_DEV : 9;
    struct pid_namespace* space = task_pid_namespace();   /* proc shows the mounter's pid namespace */
    if (!strcmp(type, "proc") && space && space != pid_namespace_root()) { m->pid_view = space; pid_namespace_retain(space); }
    set_path(m, target);
    if ((e = graft(m, target, NULL))) entry_free(m);
    return e;
}
static int mount_filesystem(const struct mount_ops* ops, struct block_partition* part, const char* source, const char* target, const char* type, uint64_t flags, char* data, bool kernel);
static int mount_new(const char* source, const char* target, const char* type, uint64_t flags, char* data, bool kernel) {
    char empty[1] = ""; if (!data) data = empty;
    bool is_virtual = virtual_root(type) || !strcmp(type, "cgroup2");
    const struct mount_ops* ops = is_virtual ? &virtual_ops : !strcmp(type, "mqueue") ? &tmpfs_mount_ops : type_named(type);
    if (!ops || (!is_virtual && !ops->mount)) return -19;   /* ENODEV: unknown filesystem type */
    struct block_partition* part = NULL;
    if (ops->flags & MOUNT_NEEDS_BLOCK) {
        if (!source || !source[0]) return -15;        /* ENOTBLK */
        KPATH(path, -12); strcpy(path, source); struct open_file* bound = NULL;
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
        if (!kernel && kernel_device_denied(S_IFBLK, storage_linux_dev(part->major, part->minor), flags & MS_RDONLY ? 1 : 3)) return -1;   /* the devices controller, as for open */
        if (part->dev->removed) return -6;
        if (part->holders) return -16;               /* mounted elsewhere or opened exclusively */
        if (part->dev->read_only) flags |= MS_RDONLY;
        part->opens++; block_get(part->dev);     /* as an open node: the lookups below may wait for a FUSE daemon */
    }
    int error = mount_filesystem(ops, part, source, target, type, flags, data, kernel);
    if (part) { part->opens--; block_put(part->dev); }   /* (an unplugged disk's records stay while the lookups wait) */
    return error;
}
static int mount_filesystem(const struct mount_ops* ops, struct block_partition* part, const char* source, const char* target, const char* type, uint64_t flags, char* data, bool kernel) {
    KPATH(parent, -12); bool created = false, is_virtual = ops->flags & MOUNT_VIRTUAL;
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
    int error = !stat_path(target, &st) ? -2 : (st.mode & S_IFMT) != S_IFDIR ? -20 : 0;
    if (is_virtual) return error ? error : mount_virtual(source, target, type, flags, data);
    struct mount* m = NULL; char* options = NULL;
    if (!error) {
        m = new_entry(); options = kalloc(4096);   /* overlay layer lists run long (Linux: a page) */
        error = !m || !options ? -12 : part && part->dev->removed ? -6 : part && part->holders ? -16 : 0;   /* (creating the directory slept) */
    }
    if (!error) {
        m->ops = ops; m->flags = flags & ~(MS_REMOUNT | MS_BIND | MS_MOVE | MS_REC | MS_SILENT | MS_PROPAGATION | MS_KERNMOUNT);
        if (flags & MS_STRICTATIME) strictatime_used = true;
        if (!kernel && !capable(CAP_SYS_ADMIN) && !ns_admin()) m->owner = mount_current_uid();
        m->sb_users = 1;
        strncpy(m->type, type, sizeof(m->type) - 1); strncpy(m->source, source && source[0] ? source : "none", sizeof(m->source) - 1);
        m->dev_number = part ? storage_linux_dev(part->major, part->minor) : new_anonymous_dev();
        set_path(m, target);   /* drivers may log it */
        if (part) { part->holders++; block_get(part->dev); m->part = part; }
        strncpy(options, data, 4095); options[4095] = 0;
        error = ops->mount(m, options);
        if (!error && (error = graft(m, target, NULL))) ops->unmount(m, true);
        if (!error) m->created_dir = created;
    }
    if (options) kfree(options, 4096);
    if (error) {
        if (m) entry_free(m);   /* (and lets go of the device) */
        if (created) { fat32_file_t gone; if (!mnt_detach_path(target, &gone) && gone.detached) mnt_dispose_file(&gone); }
        return error;
    }
    vga_print("[64] MOUNT "); vga_print(m->source); vga_print(" on "); vga_print(m->path); vga_print(" type "); vga_print(m->type);
    vga_print(readonly(m) ? " (ro)\n" : " (rw)\n");
    return 0;
}
static bool kernel_view(const char* path) {   /* a path the kernel serves itself (proc, sys, cgroupfs, device nodes) */
    return proc_path(path) || device_lookup(path) >= 0 || cgroupfs_path(path) || !strcmp(path, "/dev");
}
static bool locked_below(const struct mount* from, const char* path) {   /* a locked entry hides something below path (Linux has_locked_children) */
    unsigned n = strlen(path);
    for (const struct mount* c = from->next; c; c = c->next)
        if (c->above == from && c->locked && !c->detached && c->path_length > n && !strncmp(c->path, path, n) && (n == 1 || c->path[n] == '/')) return true;
    return false;
}
/* The entry of a bind of `source`, which `from` covers: the same view when it is from's mount point, else the directory
 * or file below it. It stays in from's peer group, so later mounts below the source appear in the bind too. */
static struct mount* bind_entry(const char* source, struct mount* from, uint64_t flags, bool directory, int* error) {
    struct mount* m; bool host = from == &from->home->root;
    if (!host && from->path_length == strlen(source)) m = clone_entry(from);
    else {
        KPATH_TRY(inner); if (!inner) { *error = -12; return NULL; }
        if (!entry_path(from, source, inner)) { *error = -36; return NULL; }
        if ((m = new_entry())) {
            bool view = from->virtual_mount || (host && kernel_view(source));
            if (view) {
                if (host) strcpy(inner, source);
                m->ops = &virtual_ops; m->virtual_mount = true;
                strcpy(m->type, !strncmp(inner, "/proc", 5) ? "proc" : cgroupfs_path(inner) ? "cgroup2" : !strncmp(inner, "/sys", 4) ? "sysfs" : "devtmpfs");
                m->dev_number = !strncmp(inner, "/proc", 5) ? 7 : cgroupfs_path(inner) ? CGROUP_DEV : !strncmp(inner, "/sys", 4) ? 12 : 9;
                m->flags = from->flags;
                if ((m->pid_view = from->pid_view)) pid_namespace_retain(m->pid_view);
                char pinned[64]; if (!directory && (m->ns_pin = proc_pin_namespace(source, pinned))) strcpy(inner, pinned);   /* the namespace itself, not the task */
            } else {
                struct mount* fs = from->ops ? mount_superblock(from) : NULL;
                if (fs) { m->bound = fs; m->ops = fs->ops; m->dev_number = fs->dev_number; fs->sb_users++; strcpy(m->type, fs->type); strcpy(m->options, fs->options); }
                else { m->dev_number = 1; strcpy(m->type, disk_posix() ? "ext4" : "vfat"); }
                /* bubblewrap binds a temporary file and immediately unlinks it. tmpfs keeps an
                 * unlinked regular inode while its cache is held (tmpfs.c t_cache, disk_inode_live). */
                if (!directory && fs && fs->ops == &tmpfs_mount_ops) {
                    fat32_file_t file;
                    if ((*error = fs_lookup(fs, inner, NULL, &file))) { entry_drop(m); return NULL; }
                    if ((file.mode & S_IFMT) == S_IFREG) {
                        m->file_pin = fs->ops->cache(fs, &file, true);
                        if (!m->file_pin) { *error = -12; entry_drop(m); return NULL; }
                        memory_file_retain(m->file_pin);
                    }
                }
                m->flags = from->flags & COPIED_FLAGS;
            }
            strcpy(m->subdir, inner); m->lock_flags = from->lock_flags;
            if (!host) strcpy(m->source, from->source); else if (view) strcpy(m->source, m->type); else root_source(m->source);   /* the filesystem's own name (Linux) */
            if (!view || !host) { m->group = peers(from) ? from->group : 0; m->master = from->master; }
        }
    }
    if (!m) { *error = -12; return NULL; }
    m->locked = false; m->flags |= flags & (LOCKABLE | MS_NODIRATIME | MS_NOSYMFOLLOW); m->file_bind = !directory; m->owner = ~0U;
    if (flags & ATIME_MODES) m->flags = (m->flags & ~ATIME_MODES) | (flags & ATIME_MODES);   /* abi3b: + nosymfollow and the atime flags (open_tree + mount_setattr) */
    if (flags & MS_STRICTATIME) strictatime_used = true;
    set_path(m, source); return m;
}
static int bind_at(const char* source, const char* target, uint64_t flags, bool beneath) {   /* beneath: under the topmost mount at target */
    if (!ns_admin()) return -1;
    struct linux_stat ss, ts;
    if (!stat_path(source, &ss) || !stat_path(target, &ts)) return -2;
    bool directory = (ss.mode & S_IFMT) == S_IFDIR;
    if (directory != ((ts.mode & S_IFMT) == S_IFDIR)) return -20;
    if (!directory && task_net_shadow()) return -22;   /* Android's container: its init would switch on the PC mode with pc.xml */
    struct mount* from = find_in(mntns_now(), source);
    if (from->unbindable) return -22;
    if (!(flags & MS_REC) && locked_below(from, source)) return -22;           /* would reveal what locked mounts cover */
    /* Linux can_move_mount_beneath: under a mount that something is mounted on, not a locked one or the namespace's root */
    struct mount* over = beneath ? entry_at(target) : NULL;
    if (beneath && (!over || over->locked || over == mntns_now()->rooted || !strcmp(target, "/"))) return -22;
    int error = 0; struct mount *top = bind_entry(source, from, flags, directory, &error), *last = top; if (!top) return error;
    unsigned n = strlen(source);
    if ((flags & MS_REC) && directory) {   /* the mounts below the source come along */
        for (struct mount* c = from->next; c && !error; c = c->next) {
            struct mount* onto = c->above == from ? top : c->above->moving ? c->above->twin : NULL;
            if (!onto || c->detached || c->unbindable || (c->above == from && (c->path_length <= n || strncmp(c->path, source, n) || (n > 1 && c->path[n] != '/')))) continue;
            struct mount* copy = clone_entry(c); if (!copy) { error = -12; break; }
            copy->above = onto; c->twin = copy; c->moving = true; last->work = copy; last = copy;
        }
        for (struct mount* c = from->next; c; c = c->next) c->moving = false;
    }
    if (!error) error = graft(top, target, over);
    if (error) while (top) { struct mount* next = top->work; entry_drop(top); top = next; }
    return error;
}
static int mount_bind(const char* source, const char* target, uint64_t flags) { return bind_at(source, target, flags, false); }
static int mount_move(const char* source, const char* target) {
    if (!ns_admin()) return -1;
    struct linux_stat st; if (!stat_path(target, &st)) return -2;
    struct mount* m = entry_at(source);
    if (!m) return -22;
    if (m->locked || peers(m->above)) return -22;      /* Linux: not out of a shared mount either */
    if (((st.mode & S_IFMT) == S_IFDIR) == m->file_bind) return -20;
    struct mount* onto = find_in(mntns_now(), target);
    if (below(onto, m)) return -40;                    /* into itself */
    tree_of(m); int error = 0;
    if (peers(onto)) for (struct mount* t = m; t; t = t->work) if (t->unbindable) error = -22;
    if (!error) error = graft(m, target, NULL);
    tree_done(m); return error;
}
static int remount(const char* target, uint64_t flags, char* data) {
    if (!ns_admin()) return -1;
    struct mount* m = entry_at(target);
    if (!m && !strcmp(target, "/")) {    /* the root filesystem: read-only switch only through the driver */
        if (!capable(CAP_SYS_ADMIN)) return -1;
        if ((flags & MS_RDONLY) == (disk_is_readonly() ? MS_RDONLY : 0)) return 0;
        return flags & MS_RDONLY ? (mnt_sync() ? -5 : 0) : -30;
    }
    if (!m) return -22;
    uint64_t keep = LOCKABLE | MS_SYNCHRONOUS | MS_DIRSYNC | ATIME_MODES | MS_NODIRATIME | MS_LAZYTIME | MS_NOSYMFOLLOW;   /* abi3b: + nosymfollow */
    if (!(flags & (ATIME_MODES | MS_NODIRATIME))) flags |= m->flags & (ATIME_MODES | MS_NODIRATIME);   /* (one that names no atime mode keeps it: Linux path_mount) */
    if (flags & MS_STRICTATIME) strictatime_used = true;
    if (m->lock_flags & ~flags & LOCKABLE) return -1;   /* a locked mount keeps ro/nosuid/nodev/noexec (Linux MNT_LOCK_*) */
    if (in_user_namespace_mount() && (m->flags & MS_NODEV) && !(flags & MS_NODEV) && !m->virtual_mount) return -1;
    if (flags & MS_BIND) { m->flags = (m->flags & ~keep) | (flags & keep); touch_namespace(m->home); return 0; }   /* per-mount flags only */
    struct mount* sb = m->virtual_mount || !m->ops ? NULL : mount_superblock(m); int error = 0;
    bool was_ro = (sb ? sb : m)->flags & MS_RDONLY, to_ro = (flags & MS_RDONLY) && !was_ro, to_rw = !(flags & MS_RDONLY) && was_ro;
    if (sb && sb != m && in_user_namespace_mount()) return -1;   /* mounted by someone else: not its filesystem to change */
    if (sb) {
        if (to_rw && sb->part && sb->part->dev->read_only) return -13;
        sb->pins++;   /* writing back and the driver sleep */
        if (to_ro) { write_out(sb); if (sync_mount(sb) < 0) error = -5; }
        char none[1] = "";   /* abi3b: drivers parse the option string (fspick + CMD_RECONFIGURE has none) */
        if (!error && sb->ops->remount && (to_ro || to_rw || (data && data[0]))) error = sb->ops->remount(sb, flags, data ? data : none);
        if (!error && sb != m) sb->flags = (sb->flags & ~MS_RDONLY) | (flags & MS_RDONLY);   /* ro/rw is the filesystem's */
        unpin(sb); if (error) return error;
        if (!(m = entry_at(target))) return 0;
    }
    m->flags = (m->flags & ~keep) | (flags & keep);
    touch_namespace(m->home);
    return 0;
}
/* What /proc/PID/fd and the like show comes and goes: no place for a mount (Linux d80b065bb172). */
bool mount_passing_place(const char* path) {
    KPATH_VIEW(view, true); const char* p = mount_virtual_path(path, view);
    if (!strncmp(p, "/proc/", 6) && ((p[6] >= '1' && p[6] <= '9') || !strncmp(p + 6, "self/", 5) || !strncmp(p + 6, "thread-self/", 12)))
        for (p += 7; *p; p++) if (!strncmp(p, "/fd/", 4) || !strncmp(p, "/fdinfo/", 8) || !strncmp(p, "/map_files/", 11)) return true;
    return false;
}
static int resolve_target(uint64_t address, char* path, bool follow) {
    int error = kernel_user_path(address, path); if (error) return error;
    if (!path[0]) return -2;
    if (daemon_mount_point(path)) return 0;
    struct open_file* bound = NULL;
    if ((error = kernel_path_at((uint64_t)-100, path, follow, &bound))) return error;
    bool proc_handle_link_itself(struct proc_handle* handle);   /* nor a magic link to an O_PATH descriptor of a link (Linux: ENOENT; LTP mount08) */
    if (bound && proc_handle_link_itself(kernel_file_proc(bound))) return -2;
    return mount_passing_place(path) ? -2 : 0;
}
static int do_umount(const char* path, unsigned flags) {
    if (flags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -22;
    if ((flags & MNT_EXPIRE) && (flags & (MNT_FORCE | MNT_DETACH))) return -22;
    bool lazy = flags & MNT_DETACH, force = flags & MNT_FORCE;
    for (bool written = false;;) {   /* again after anything that slept */
        reap_detached();
        struct mnt_namespace* ns = mntns_now(); struct mount* m = entry_at(path);
        if (!m && ns->pivoted && !strcmp(path, ns->pivoted_from)) m = ns->pivoted;   /* runc/crun: fchdir(old root fd), umount2(".") */
        if (!m || m->detached) return -22;                     /* not a mount point */
        if (!ns_admin() && (m->owner == ~0U || m->owner != mount_current_uid())) return -1;
        if (m->locked) return -22;                             /* MNT_LOCKED: only with the mount above it */
        if (flags & MNT_EXPIRE) return -11;
        struct mount* sb = m->virtual_mount || !m->ops ? NULL : mount_superblock(m);
        if (force && !capable(CAP_SYS_ADMIN) && (!sb || sb->owner != mount_current_uid())) return -1;
        if (force && sb && (sb->ops->flags & MOUNT_FUSE)) { sb->dead = true; fuse_abort(sb); }   /* whoever waits for the daemon gets ENOTCONN, also an umount without -f, and also when this one is refused */
        if (!lazy && tree_of(m) > 1) { tree_done(m); return -16; }
        tree_done(m);
        if (!lazy && sb && sb->syncers && may_wait()) { kernel_io_sleep(&thaw_channel, native_clock_ns() + 1000000ULL); continue; }
        /* The data goes out first. A filesystem of the initial namespace (a USB drive about to be pulled) is written even
         * when copies of it live on in containers; elsewhere only the last user of a filesystem writes. */
        if (!lazy && !written && sb && has_backing(sb) && !sb->dead && (sb->sb_users <= 1 || ns == &init_mntns)) {
            sb->pins++; bool out = write_out(sb); int error = out ? sync_mount(sb) : 0; unpin(sb);
            if (!out) return -4;                               /* killed: the mount stays, and the data with it */
            if (error < 0 && !force) return -5;
            written = true; continue;
        }
        tree_of(m); int copies = mark_copies(m);
        if (copies < 0) { tree_done(m); copies_leave(false); return copies; }
        if (!lazy && sb && !(force && sb->dead) && sb_busy(sb)) {   /* EBUSY: open files on what only this entry and its copies keep */
            unsigned users = 1; if (copies) FOR_ALL_MOUNTS(c) if (c->marked && c->ops && !c->virtual_mount && mount_superblock(c) == sb) users++;
            if (users >= sb->sb_users) { tree_done(m); copies_leave(false); return -16; }
        }
        unsigned own = !lazy && sb ? sb->id : 0;
        for (struct mount *t = m, *next; t; t = next) { next = t->work; t->moving = false; leave(t); }
        if (copies) copies_leave(true);
        reap(own);
        return 0;
    }
}
/* pivot_root(new_root, put_old) in the caller's mount namespace (Linux rules): new_root a mount point other than the
 * current root, put_old at or below it; everything else of the current root's tree (and the root filesystem itself) moves
 * below put_old, the roots and working directories of the namespace's tasks that were the old root become new_root.
 * put_old == new_root stacks the old root on top of new_root ("pivot_root . ." then umount2(".", MNT_DETACH)). Paths
 * keep their names in the namespace: new_root stays where it is, and what is not below it is out of reach. */
bool filesystem_pivot(struct filesystem_state* state, const char* old_root, struct open_file* new_root);
struct open_file* kernel_directory_open(const char* path, int* error);
void kernel_directory_close(struct open_file* f);
static bool shared(const struct mount* m) { return peers(m) || (m == &m->home->root && (m->group || m->home->host_copy)); }   /* as mountinfo says */
static int pivot_root(const char* new_root, const char* put_old) {
    if (!ns_admin()) return -1;
    struct mnt_namespace* ns = mntns_now(); KPATH(path, -12); KPATH(old_root, -12); strcpy(old_root, filesystem_path(filesystem_current(), true));
    struct linux_stat a, b;
    if (!stat_path(new_root, &a) || !stat_path(put_old, &b)) return -2;
    if ((a.mode & S_IFMT) != S_IFDIR || (b.mode & S_IFMT) != S_IFDIR) return -20;
    int error; struct open_file* directory = kernel_directory_open(new_root, &error); if (!directory) return error;
    /* (from here nothing sleeps) */
    bool whole = !strcmp(old_root, "/") && !entry_at("/");
    struct mount *top = entry_at(new_root), *old = whole ? &ns->root : entry_at(old_root), *onto = find_in(ns, put_old), *view = NULL;
    struct mount *under = find_in(ns, new_root), *root = whole ? &ns->root : find_in(ns, old_root);   /* what they are on */
    error = -22;
    if (shared(onto) || (under->above && shared(under->above)) || (root->above && shared(root->above)) || under->locked) goto out;
    error = -16; if (under == root || onto == root) goto out;           /* on the root's own mount */
    error = -22;
    if (!top || !old) goto out;                                         /* both must be mount points */
    if (!below(onto, top) || !below(top, old)) goto out;                /* put_old at or below new_root, new_root below the root */
    unsigned cut = whole ? 0 : old->path_length == 1 ? 0 : old->path_length;
    tree_of(top); struct mount *first = NULL, *last = NULL;             /* the entries that move: the old tree without the new root's */
    for (struct mount* c = whole ? ns->root.next : old; c; c = c->next) {
        if (c->detached || c->moving || !below(c, old)) continue;
        if (!join(path, put_old, c == old ? "" : c->path + cut)) { tree_done(top); error = -36; goto out; }
        c->twin = NULL; if (last) last->twin = c; else first = c;
        last = c;
    }
    tree_done(top);
    if (whole) {   /* the root filesystem itself becomes visible at put_old */
        if (!(view = new_entry())) { error = -12; goto out; }
        view->dev_number = 1; strcpy(view->type, disk_posix() ? "ext4" : "vfat"); root_source(view->source);
        view->group = ns->root.group; view->master = ns->root.master; view->unbindable = ns->root.unbindable;
        ns->root.group = ns->root.master = 0; ns->root.unbindable = false; ns->host_copy = false;
        set_path(view, put_old); view->above = onto; link_before(ns, view, NULL);
    }
    struct mount* outside = whole ? &ns->root : old->above; bool locked = !whole && old->locked;
    bool rooted = whole || old == ns->rooted || (!ns->rooted && old->path_length == 1);   /* not a chroot's mount: the namespace's own root changes */
    if (!whole) old->locked = false;                                    /* (Linux: the lock goes over to the new root) */
    for (struct mount *c = first, *next; c; c = next) {                 /* behind the new root's tree, in their order */
        next = c->twin; if (join(path, put_old, c == old ? "" : c->path + cut)) set_path(c, path);
        if (whole && c->above == &ns->root) c->above = view;
        if (c == old) c->above = onto;
        unlink_entry(c); link_before(ns, c, NULL);
    }
    top->above = outside; if (locked) top->locked = true;
    strcpy(ns->pivoted_from, old_root); ns->pivoted = whole ? view : old; if (rooted) ns->rooted = top;
    /* every task of this namespace whose root or working directory was the old root */
    for (uint32_t pid = task_next_id(0, 0); pid; pid = task_next_id(0, pid))
        for (uint32_t tid = task_next_id(pid, 0); tid; tid = task_next_id(pid, tid)) {
            struct filesystem_state* fs = task_filesystem(tid);
            if (fs && filesystem_mntns(fs) == (ns == &init_mntns ? NULL : ns)) filesystem_pivot(fs, old_root, directory);
        }
    filesystem_pivot(filesystem_current(), old_root, directory);
    error = 0;
out:
    kernel_directory_close(directory);
    return error;
}
static void set_propagation(struct mount* m, uint64_t kind) {   /* fs/pnode.c change_mnt_propagation */
    struct mnt_namespace* ns = m->home; if (m == &ns->root) ns->host_copy = false;
    if (kind == MS_SHARED) {
        m->unbindable = false;
        if (m->group == HOST_GROUP) host_shared = true; else if (!m->group) m->group = next_group++;
        return;
    }
    unsigned group = m->group; bool others = false;
    if (group) { FOR_ALL_NODES(x) if (x != m && x->group == group) others = true; leave_group(m); }
    if (others) m->master = group;                        /* a slave of its former peers */
    if (kind != MS_SLAVE) { m->master = 0; m->unbindable = kind == MS_UNBINDABLE; }
}
static int propagation(const char* target, uint64_t flags) {
    if (!ns_admin()) return -1;
    uint64_t kind = flags & MS_PROPAGATION;
    if (kind & (kind - 1)) return -22;                    /* exactly one type */
    if (flags & ~(MS_PROPAGATION | MS_REC | MS_SILENT)) return -22;
    struct mnt_namespace* ns = mntns_now(); struct mount* m = entry_at(target); unsigned n = 0;
    if (!m && !strcmp(target, "/")) m = &ns->root;
    if (!m && !strcmp(target, filesystem_path(filesystem_current(), true))) {
        /* "/" of a chrooted task whose root is no mount point: the mount its root is in answers for it, with the mounts
         * below that root (Android's init makes its "/" shared, zygote a slave: their mounts are set up by it) */
        m = find_in(ns, target); n = strlen(target);
    }
    if (!m) {
        int mount_api_fd_propagation(const char* path, uint64_t kind, bool recursive);   /* mountapi.c: /proc/self/fd/N of a mount object */
        return mount_api_fd_propagation(target, kind, (flags & MS_REC) != 0);
    }
    if (!(flags & MS_REC)) { set_propagation(m, kind); return 0; }
    tree_of(m);
    for (struct mount* c = m; c; c = c->work) {
        c->moving = false;
        if (c == m || !n || (c->path_length > n && !strncmp(c->path, target, n) && c->path[n] == '/')) set_propagation(c, kind);
    }
    return 0;
}
int64_t mount_call(struct registers* r) {
    KPATH(target, -12); int error;
    if (r->rax == 166) {                                    /* umount2(target, flags) */
        /* A mount point's own full path is taken as it is: the walk would ask its FUSE daemon, and that one may be silent
         * (Linux: LOOKUP_MOUNTPOINT). */
        if ((error = kernel_user_path(r->rdi, target))) return error;
        if ((filesystem_chrooted() || !entry_at(target)) && (error = resolve_target(r->rdi, target, !(r->rsi & UMOUNT_NOFOLLOW)))) return error;
        return do_umount(target, (unsigned)r->rsi);
    }
    if (r->rax == 155) {                                    /* pivot_root(new_root, put_old) */
        KPATH(put_old, -12);
        if ((error = resolve_target(r->rdi, target, true)) || (error = resolve_target(r->rsi, put_old, true))) return error;
        reap_detached();
        return pivot_root(target, put_old);
    }
    /* mount(source, target, fstype, flags, data) */
    uint64_t flags = r->r10;
    if ((flags & 0xFFFF0000ULL) == 0xC0ED0000ULL) flags &= 0xFFFF;   /* MS_MGC_VAL */
    KPATH(source, -12); KPATH(data, -12); char type[64] = "";   /* (the option string: up to one page, as Linux) */
    if (r->rdi && (error = copy_user_string(r->rdi, source, FAT32_PATH_MAX))) return error;
    if ((error = resolve_target(r->rsi, target, true))) {
        /* udisks-style user mounts: /media/<user>/<name> may not exist yet, mount_new creates it */
        KPATH(parent, -12);
        if (error != -2 || kernel_user_path(r->rsi, target) || !user_media_target(target, parent)) return error;
    }
    if (r->rdx && (error = copy_user_string(r->rdx, type, sizeof(type)))) return error;
    if (r->r8 && (error = copy_user_string(r->r8, data, FAT32_PATH_MAX))) return error == -36 ? -22 : error;
    reap_detached();
    if (flags & MS_REMOUNT) return remount(target, flags, data);
    if (flags & MS_BIND) {
        if (mount_proc_exe_source(source)) return -22;
        KPATH(path, -12); strcpy(path, source); struct open_file* bound = NULL;
        if ((error = kernel_path_at((uint64_t)-100, path, true, &bound))) return error;
        return mount_bind(path, target, flags);
    }
    if (flags & MS_MOVE) {
        KPATH(path, -12); strcpy(path, source); struct open_file* bound = NULL;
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
    m->pins++;
    if (!readonly(m) && has_backing(m)) memory_file_writeback(false, 0, ~0ULL);   /* allocations happen at write-back (as the FAT root's statfs) */
    struct mount_statfs s; memset(&s, 0, sizeof(s)); s.block_size = 4096; s.name_max = 255;
    if (!m->dead && m->ops->statfs) m->ops->statfs(m, &s);
    unpin(m);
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
    struct mount* m = mount_find(path, NULL); if (!m) return false;
    uint64_t both = m->flags | (mount_superblock(m)->flags & (MS_SYNCHRONOUS | MS_MANDLOCK));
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
static void resolved_done(struct resolved* t) { kpath_free(t->path); }   /* abi3b: path = a PATH_MAX buffer (kpath.c), NULL without memory (resolve_at) */
#define RESOLVED(name) struct resolved name __attribute__((cleanup(resolved_done))) = {.path = kpath_alloc()}
static int resolve_at(uint64_t directory, uint64_t address, bool follow, bool empty_ok, struct resolved* t) {
    t->bound = NULL; t->disk = false; t->mounted = false;
    if (!t->path) return -12;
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
    int error = resolve_at(directory, address, follow, empty_ok, &t);
    if (error) return error == -12;   /* (without memory not the root's file either: the call itself reports it) */
    if (t.disk) return t.mounted;
    return mount_path(t.path);    /* not existing yet: the parent's filesystem decides (mknod) */
}
/* chown/chmod family on cgroupfs files and directories (cgroup.c: delegation by ownership). */
static bool cgroupfs_target(struct registers* r, char* path) {   /* path: 1024 bytes (cgroup.c's paths are shorter) */
    uint64_t dirfd = AT_FDCWD, address = 0, flags = 0; bool fd_only = false;
    switch (r->rax) {
    case 90: case 92: address = r->rdi; break;
    case 94: address = r->rdi; flags = AT_NOFOLLOW; break;
    case 268: dirfd = r->rdi; address = r->rsi; break;
    case 452: dirfd = r->rdi; address = r->rsi; flags = r->r10; break;
    case 260: dirfd = r->rdi; address = r->rsi; flags = r->r8; break;
    case 93: fd_only = true; break;
    default: return false;
    }
    struct open_file* bound = NULL; const char* place = NULL;
    RESOLVED(t);
    if (fd_only) bound = kernel_file(r->rdi);
    else {
        if (resolve_at(dirfd, address, !(flags & AT_NOFOLLOW), (flags & AT_EMPTY) != 0, &t)) return false;
        if (!(bound = t.bound)) place = t.path;
    }
    if (!place) { if (!bound || !kernel_file_proc(bound)) return false; place = fd_internal_path(bound); }
    place = mount_virtual_head(place, path, 1024); if (strlen(place) > 1022) return false;
    if (place != path) strcpy(path, place);
    return cgroupfs_path(path);
}
static bool cgroupfs_attribute(struct registers* r, int64_t* result) {
    char path[1024];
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
    { char path[1024]; if (cgroupfs_target(r, path)) return true; }
    if (!mounts) return false;
    switch (r->rax) {
    case 90: case 92: case 132: case 235: case 133: case 76: return path_argument_on_mount(AT_FDCWD, r->rdi, true, false);
    case 94: return path_argument_on_mount(AT_FDCWD, r->rdi, false, false);
    case 93: case 91: case 285: case 190: case 193: case 196: case 199: { struct open_file* f = kernel_file(r->rdi); fat32_file_t* d = f ? kernel_file_disk(f) : NULL; return d && d->mount; }
    case 188: case 191: case 194: case 197: return path_argument_on_mount(AT_FDCWD, r->rdi, true, false);
    case 189: case 192: case 195: case 198: return path_argument_on_mount(AT_FDCWD, r->rdi, false, false);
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
static bool through_readonly(const struct resolved* t) {   /* Linux mnt_want_write: also a read-only bind of a writable filesystem */
    return mount_path_readonly(t->bound ? fd_internal_path(t->bound) : t->path);
}
static int chmod_file(struct resolved* t, uint64_t mode) {
    if (!t->disk) return -2;
    if (t->file.iflags & 0x30U) return -1;   /* abi3b: immutable / append-only (Linux notify_change) */
    struct mount* m = mount_by_id(t->file.mount); if (!m) return -5;
    if (readonly(m) || through_readonly(t)) return -30;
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
    struct resolved t = {.bound = f, .disk = true, .mounted = true, .file = *disk}; mnt_refresh_file(&t.file);
    return chmod_file(&t, mode);
}
static int chown_file(struct resolved* t, uint32_t user_uid, uint32_t user_gid) {
    if (!t->disk) return -2;
    if (t->file.iflags & 0x30U) return -1;   /* abi3b */
    struct mount* m = mount_by_id(t->file.mount); if (!m) return -5;
    if (through_readonly(t)) return -30;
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
static int utimes_cached(fat32_file_t* f, struct memory_file* cache, int64_t atime, int64_t mtime) {
    if (cache) { int error = memory_file_sync(cache, 0, ~0ULL); if (error) return error; mnt_refresh_file(f); }
    int64_t now = (int64_t)native_realtime_ns();
    struct mount_attr attr = {.valid = EXT4_ATTR_CTIME, .ctime = now};
    if (atime != TIME_OMIT) { attr.valid |= EXT4_ATTR_ATIME; attr.atime = atime == TIME_NOW ? now : atime; }
    if (mtime != TIME_OMIT) { attr.valid |= EXT4_ATTR_MTIME; attr.mtime = mtime == TIME_NOW ? now : mtime; }
    int error = setattr_file(f, &attr); if (error) return error;
    if (cache && mtime != TIME_OMIT) cache->changed = (uint64_t)f->mtime;
    file_refresh_views(f); return 0;
}
static int utimes_file(struct resolved* t, int64_t atime, int64_t mtime) {
    if (!t->disk) return -2;
    if (atime == TIME_OMIT && mtime == TIME_OMIT) return 0;
    /* abi3b: Linux notify_change - immutable: EPERM; append-only: only "now" for both */
    if ((t->file.iflags & 0x10U) || ((t->file.iflags & 0x20U) && !(atime == TIME_NOW && mtime == TIME_NOW))) return -1;
    struct mount* m = mount_by_id(t->file.mount); if (!m) return -5;
    if (readonly(m) || through_readonly(t)) return -30;
    fat32_file_t* f = &t->file;
    bool explicit = (atime != TIME_NOW && atime != TIME_OMIT) || (mtime != TIME_NOW && mtime != TIME_OMIT);
    if (mount_current_uid() != f->uid && !capable_on(f, CAP_FOWNER)) {
        if (explicit) return -1;
        if (mode_check(m, f, DISK_MAY_WRITE, false)) return -13;
    }
    struct memory_file* cache = f->is_dir ? NULL : memory_file_disk_find(f);
    if (cache) memory_file_retain(cache);   /* waits for a FUSE daemon below: the file's last user may close it meanwhile */
    int error = utimes_cached(f, cache, atime, mtime);
    if (cache) memory_file_release(cache);
    return error;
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
    KPATH(path, -12); struct open_file* bound;
    if ((error = kernel_user_path(newaddr, path))) return error;
    if (!path[0]) return -2;
    if ((error = kernel_path_at(newdir, path, false, &bound)) || (error = landlock_refer(source.path, source.bound, path, false, false))) return error;
    fat32_file_t existing;
    if (bound || mnt_lookup(path, &existing)) return -17;
    if (!source.disk) return -2;
    TARGET(a, -12); TARGET(b, -12); bool am = translate(source.path[0] ? source.path : path, &a), bm = translate(path, &b);
    if (!source.file.mount || !bm || !b.fs || b.fs->id != source.file.mount || (am && a.fs != b.fs)) return -18;
    if (source.file.is_dir) return -1;
    if (readonly(b.fs) || readonly(b.m)) return -30;
    if ((error = disk_may_link(&source.file)) || (error = mnt_parent_access(path))) return error;
    struct mount* m = b.fs;
    if (!m->ops->link) return -1;                         /* vfat, exfat: no hard links (EPERM) */
    m->pins++; error = m->ops->link(m, &source.file, b.rest); unpin(m); if (error) return error;
    mnt_refresh_file(&source.file); file_refresh_views(&source.file);
    return 0;
}
static int mknod_path(uint64_t directory, uint64_t address, uint64_t mode, uint64_t dev) {
    uint32_t type = (uint32_t)mode & S_IFMT;
    if (!type) type = S_IFREG;
    if (type != S_IFREG && type != S_IFCHR && type != S_IFBLK && type != S_IFIFO && type != S_IFSOCK) return -22;
    if ((type == S_IFCHR || type == S_IFBLK) && !(type == S_IFCHR && dev == 0) && (!capable(CAP_MKNOD) || kernel_device_denied(type, (uint32_t)dev, 4))) return -1;   /* whiteouts (0:0) need no capability (Linux 5.8) */
    KPATH(path, -12); int error = kernel_user_path(address, path); if (error) return error;
    if (!path[0]) return -2;
    struct open_file* bound;
    if ((error = kernel_path_at(directory, path, false, &bound)) || (error = landlock_make(path, type))) return error;
    fat32_file_t file;
    if (bound || mnt_lookup(path, &file)) return -17;
    if ((error = mnt_parent_access(path))) return error;
    return mnt_create_node(path, type | ((uint32_t)mode & 07777), (uint32_t)dev, NULL, &file);
}
/* A punched or zeroed range reads as zeros through the page cache and every mapping too. */
static void cache_zero(struct memory_file* cache, uint64_t offset, uint64_t end) {
    for (uint64_t at = offset & ~4095ULL; at < end && at < cache->size; at += 4096) {
        uint64_t frame = memory_file_page(cache, at / 4096, false); if (!frame) continue;
        uint64_t from = at < offset ? offset - at : 0, to = end - at < 4096 ? end - at : 4096;
        memset((uint8_t*)phys_to_virt(frame) + from, 0, to - from);
    }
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
        if (!(fd_status_flags(f) & 3)) return -9;   /* only through a descriptor open for writing (O_PATH: no bits), as do_fallocate in vfs.c */
        if (!(r->rsi & 1) && r->rdx + r->r10 > task_file_size_limit()) { task_thread_signal(0, (int32_t)task_visible_pid(task_tid()), 25); return -27; }   /* RLIMIT_FSIZE */
        mnt_write_privs(disk);   /* set-ID bits go as with a write (Linux file_modified) */
        if (disk->is_dir) return -21;
        struct mount* m = enter(disk->mount); if (!m) return -5;
        struct memory_file* cache = kernel_file_memory(f); int e = readonly(m) ? -30 : !m->ops->fallocate ? -95 : 0;
        bool own = cache && cache->disk.mount == disk->mount;   /* an overlay file: the cache is its real file's */
        if (!e && cache && !(e = memory_file_sync(cache, 0, ~0ULL)) && own) *disk = cache->disk;
        if (!e) { e = m->ops->fallocate(m, disk, (unsigned)r->rsi, r->rdx, r->r10); disk->mount = m->id; }
        unpin(m); if (e) return e;
        if (cache) { if (own) cache->disk = *disk; if (disk->size > cache->size) { cache->size = disk->size; cache->valid_size = disk->size; } }
        if (cache && (r->rsi & 0x12)) cache_zero(cache, r->rdx, r->rdx + r->r10);   /* punched or zeroed */
        file_refresh_views(disk); return 0;
    }
    }
    return vfs_call(r);
}

/* ---- /proc/mounts, /proc/self/mountinfo ---- */
/* The text goes straight into the reader's buffer: a mount point may have PATH_MAX characters, escaped four times that.
 * What does not fit ends it: `full` (the line begun last is taken back, mount_line). */
struct text { char* out; unsigned used, capacity; bool full; };
static void add(struct text* t, const char* text) {
    unsigned n = strlen(text);
    if (t->full || t->used + n >= t->capacity) { t->full = true; return; }
    memcpy(t->out + t->used, text, n + 1); t->used += n;
}
static void add_number(struct text* t, const char* before, uint64_t value) { char number[24]; number64(value, number); add(t, before); add(t, number); }
static void add_escaped(struct text* t, const char* in) {   /* spaces, tabs, newlines and backslashes as octal (seq_file mangle) */
    for (; *in; in++) {
        bool octal = *in == ' ' || *in == '\t' || *in == '\n' || *in == '\\';
        if (t->full || t->used + 4 >= t->capacity) { t->full = true; return; }
        if (octal) { t->out[t->used++] = '\\'; t->out[t->used++] = (char)('0' + ((*in >> 6) & 7)); t->out[t->used++] = (char)('0' + ((*in >> 3) & 7)); t->out[t->used++] = (char)('0' + (*in & 7)); }
        else t->out[t->used++] = *in;
    }
    t->out[t->used] = 0;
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
 * its root directory, entries outside that root left out (vold and fs_mgr in Android's chroot match /proc/mounts against
 * /mnt/user/..., /storage/...). A root that is no mount point is shown as the mount it is in. The kernel's own proc, sys
 * and dev mounts are entries only in copies of the initial namespace; its own tables list them as text. */
static unsigned entry_id(const struct mount* m) {   /* initial-namespace superblocks: 20 + st_dev (statx/name_to_handle_at); the others above every st_dev in use, so no two lines share one */
    if (!m->above) return 21;
    return m->home == &init_mntns && !m->bound && !m->virtual_mount && m->ops ? (unsigned)(20 + m->dev_number) : 0x40000000U + m->id;
}
/* statx STATX_MNT_ID(_UNIQUE), name_to_handle_at and fdinfo mnt_id: the mountinfo id of the mount `path` resolves through
 * (a bind mount has its own), else 20 + st_dev (the root filesystem: 21; the initial namespace's /proc, /sys, /dev) */
uint64_t mount_statx_id(const char* path, uint64_t dev) {
    struct mount* m = path && path[0] == '/' ? mount_find(path, NULL) : NULL;
    return m ? entry_id(m) : 20 + dev;
}
/* a mountinfo id of the caller's namespace, reachable from its root or not (statmount/listmount: EPERM for a mount outside a
 * chroot without CAP_SYS_ADMIN, Linux is_path_reachable) */
bool mount_id_in_namespace(uint32_t id) {
    struct mnt_namespace* ns = mntns_now();
    if (id == 21 || (ns == &init_mntns && (id == 27 || (id >= 29 && id <= 34)))) return true;   /* the fixed lines (mount_proc_text) */
    for (const struct mount* m = ns->root.next; m; m = m->next) if (!m->detached && entry_id(m) == id) return true;
    return false;
}
static void add_root(struct text* t, const struct mount* m) {   /* mountinfo field 4: the mount's root inside its filesystem */
    if (!m->virtual_mount) { add(t, "/"); add_escaped(t, m->subdir); return; }
    const char* base = !strncmp(m->subdir, "/sys/fs/cgroup", 14) ? "/sys/fs/cgroup" : !strncmp(m->subdir, "/proc", 5) ? "/proc" :
                       !strncmp(m->subdir, "/dev/pts", 8) ? "/dev/pts" : !strncmp(m->subdir, "/sys", 4) ? "/sys" : "/dev";
    const char* rest = m->subdir + strlen(base);
    add_escaped(t, *rest ? rest : "/");
}
static void mount_line(struct text* t, const struct mount* m, const char* shown, bool info) {
    char per[160], super[300], device[80]; const char* source = m->source; unsigned begin = t->used;
    bool root_fs = !m->above;
    if (root_fs) { root_source(device); source = device; }
    const char* type = !root_fs ? m->type : disk_posix() ? "ext4" : "vfat", *rw = disk_is_readonly() ? "ro" : "rw";
    per[0] = super[0] = 0;
    if (root_fs) { strcat(per, rw); strcat(per, ",relatime"); strcat(super, rw); if (!disk_posix()) strcat(super, ",fmask=0077,dmask=0077"); }
    else { options_text(m, per, sizeof(per), false); options_text(mount_superblock((struct mount*)m), super, sizeof(super), true); }
    if (!info) {   /* /proc/mounts: per-mount and superblock options in one list */
        add_escaped(t, source); add(t, " "); add_escaped(t, shown); add(t, " "); add(t, type); add(t, " "); add(t, per);
        if (root_fs && !disk_posix()) add(t, ",fmask=0077,dmask=0077,codepage=437,iocharset=utf8");
        if (!root_fs) add(t, super + 2);
        add(t, " 0 0\n");
    } else {
        uint64_t dev = m->dev_number;
        add_number(t, "", entry_id(m)); add_number(t, " ", root_fs ? 1 : entry_id(m->above));
        add_number(t, " ", ((dev >> 8) & 0xFFF) | ((dev >> 32) & ~0xFFFULL)); add_number(t, ":", (dev & 0xFF) | ((dev >> 12) & 0xFFFFFF00ULL));
        add(t, " "); add_root(t, m); add(t, " "); add_escaped(t, shown); add(t, " "); add(t, per);
        if (m->group) add_number(t, " shared:", m->group); else if (root_fs && m->home->host_copy) add(t, " shared:1");
        if (m->master && !(root_fs && m->home->host_copy)) add_number(t, " master:", m->master);
        if (m->unbindable) add(t, " unbindable");
        add(t, " - "); add(t, type); add(t, " "); add_escaped(t, source); add(t, " "); add(t, super); add(t, "\n");
    }
    if (t->full) { t->used = begin; t->out[begin] = 0; }
}
unsigned mount_proc_text(char* out, unsigned capacity, bool info) {
    struct mnt_namespace* ns = mntns_now(); struct text text = {out, 0, capacity, false}; out[0] = 0;
    const char* root = filesystem_path(filesystem_current(), true); unsigned length = strlen(root);
    const struct mount* base = find_in(ns, root);
    if (!base->above || base->path_length != length) mount_line(&text, base, "/", info);
    if (ns == &init_mntns && length == 1)
        add(&text, info ?
            "27 21 0:7 / /proc rw,nosuid,nodev,noexec,relatime shared:2 - proc proc rw\n"
            "32 21 0:12 / /sys rw,nosuid,nodev,noexec,relatime shared:6 - sysfs sysfs rw\n"
            "29 21 0:9 / /dev rw,nosuid shared:3 - devtmpfs devtmpfs rw\n"
            "31 29 0:11 / /dev/pts rw,nosuid,noexec,relatime shared:4 - devpts devpts rw,gid=5,mode=620,ptmxmode=666\n"
            "30 29 0:10 / /dev/shm rw,nosuid,nodev shared:5 - tmpfs tmpfs rw\n"
            "33 32 0:13 / /sys/fs/cgroup rw,nosuid,nodev,noexec,relatime shared:7 - cgroup2 cgroup2 rw,nsdelegate\n"
            "34 33 0:15 / /sys/fs/cgroup/devices rw,nosuid,nodev,noexec,relatime shared:8 - cgroup cgroup rw,devices\n" :
            "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
            "sysfs /sys sysfs rw,nosuid,nodev,noexec,relatime 0 0\n"
            "devtmpfs /dev devtmpfs rw,nosuid 0 0\n"
            "devpts /dev/pts devpts rw,nosuid,noexec,relatime,gid=5,mode=620,ptmxmode=666 0 0\n"
            "tmpfs /dev/shm tmpfs rw,nosuid,nodev 0 0\n"
            "cgroup2 /sys/fs/cgroup cgroup2 rw,nosuid,nodev,noexec,relatime,nsdelegate 0 0\n"
            "cgroup /sys/fs/cgroup/devices cgroup rw,nosuid,nodev,noexec,relatime,devices 0 0\n");
    for (const struct mount* m = ns->root.next; m && !text.full; m = m->next) {
        if (m->detached || (length > 1 && (strncmp(m->path, root, length) || (m->path[length] && m->path[length] != '/')))) continue;
        mount_line(&text, m, length == 1 ? m->path : m->path[length] ? m->path + length : "/", info);
    }
    return text.used;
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
        {"nodiratime", MS_NODIRATIME, 0}, {"nosymfollow", MS_NOSYMFOLLOW, 0}, {"dirsync", MS_DIRSYNC, 0}, {"auto", 0, 0}, {"nofail", 0, 0}, {"user", MS_NOSUID | MS_NODEV | MS_NOEXEC, 0},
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
        KPATH_TRY(device); if (!device) break;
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
uint64_t mount_path_flags(const char* path) { struct mount* m = mount_find(path, NULL); return (m ? m : &mntns_now()->root)->flags; }
bool mount_type_known(const char* type) {
    if (virtual_root(type) || !strcmp(type, "cgroup2") || !strcmp(type, "mqueue")) return true;
    const struct mount_ops* ops = type_named(type); return ops && ops->mount;
}
int mount_api_new(const char* source, const char* target, const char* type, uint64_t flags, char* data) { reap_detached(); return mount_new(source, target, type, flags, data, false); }
int mount_api_bind(const char* source, const char* target, uint64_t flags) { reap_detached(); return mount_bind(source, target, flags); }
/* abi3b: move_mount(MOVE_MOUNT_BENEATH) of a cloned tree (Linux 6.5): the new entries go just below the topmost mount at
 * target; that one stays what the path shows, the new one shows once it is unmounted (LTP move_mount03). */
int mount_api_bind_beneath(const char* source, const char* target, uint64_t flags) { reap_detached(); return bind_at(source, target, flags, true); }
int mount_api_move(const char* source, const char* target) { reap_detached(); return mount_move(source, target); }
int mount_api_remount(const char* target, uint64_t flags, char* data) { reap_detached(); return remount(target, flags, data); }
/* the mount whose root `path` is: 1 (*flags, *type), 0 the root filesystem ("/"), -EINVAL not a mount root */
int mount_api_root(const char* path, uint64_t* flags, char* type, unsigned capacity) {
    struct mount* m = entry_at(path); if (!m && strcmp(path, "/")) return -22;
    const struct mount* at = m ? m : &mntns_now()->root;
    *flags = (m ? m->flags : disk_is_readonly() ? MS_RDONLY : 0) | (shared(at) ? MS_SHARED : 0);
    strncpy(type, m ? m->type : disk_posix() ? "ext4" : "vfat", capacity - 1); type[capacity - 1] = 0; return m != NULL;
}
/* mount_setattr's propagation (MS_SHARED/SLAVE/PRIVATE/UNBINDABLE, AT_RECURSIVE: the whole subtree), as mount(2) */
int mount_api_propagation(const char* path, uint64_t kind, bool recursive) { return propagation(path, kind | (recursive ? MS_REC : 0)); }
/* mount_setattr's per-mount flags for the mount at path, recursive: and for all below it, or for none (Linux) */
int mount_api_flags(const char* path, uint64_t set, uint64_t clear, bool recursive) {
    if (!ns_admin()) return -1;
    reap_detached();
    struct mount* m = entry_at(path); if (!m) return -22;
    tree_of(m); if (!recursive) { tree_done(m); m->work = NULL; }
    int error = 0;
    for (struct mount* c = m; c; c = c->work) {
        uint64_t next = (c->flags & ~clear) | set;
        if ((c->lock_flags & ~next & LOCKABLE) || (in_user_namespace_mount() && !c->virtual_mount && (c->flags & MS_NODEV) && !(next & MS_NODEV))) error = -1;
    }
    for (struct mount* c = m; c; c = c->work) { c->moving = false; if (!error) c->flags = (c->flags & ~clear) | set; }
    if (!error) { if (set & MS_STRICTATIME) strictatime_used = true; touch_namespace(m->home); }
    return error;
}
/* Linux may_mount(): CAP_SYS_ADMIN over the user namespace that owns the caller's mount namespace (the new mount API) */
bool mount_may_mount(void) { return ns_admin(); }
/* ---- mount namespaces: lifetime, copies (CLONE_NEWNS), setns, /proc/PID/ns/mnt ---- */
struct mnt_namespace* mntns_get(struct mnt_namespace* ns) { if (!ns) ns = &init_mntns; ns->references++; return ns; }
void mntns_put(struct mnt_namespace* ns) {
    if (!ns) return;
    if (!ns->references) panic("mount namespace reference underflow");
    if (--ns->references || ns == &init_mntns) return;
    for (struct mnt_namespace** link = &all_namespaces; *link; link = &(*link)->next_ns) if (*link == ns) { *link = ns->next_ns; break; }   /* it receives nothing any more */
    leave_group(&ns->root);
    while (ns->tail != &ns->root) unmount_from(ns, ns->tail, false);   /* newest first: children before their parents */
    if (ns->owner) namespace_release(ns->owner);
    arena_free((uint64_t)ns, sizeof(*ns));
}
uint64_t mntns_inode(struct mnt_namespace* ns) { return (ns ? ns : &init_mntns)->inode; }
static struct mount* find_view(struct mnt_namespace* ns, const char* path) {   /* the copied kernel view that covers a place of the initial tree */
    struct mount* best = &ns->root; unsigned length = strlen(path);
    for (struct mount* v = ns->root.next; v; v = v->next) if (v->virtual_mount && !v->twin && prefix_of(v, path, length) && v->path_length >= best->path_length) best = v;
    return best;
}
/* A copy of `from`: every entry in order (superblocks shared, peer groups joined; a less privileged owner's copies are
 * slaves). Linux lock_mnt_tree: when the new
 * namespace belongs to another user namespace than the old one, every copied mount is locked (MNT_LOCKED) with its
 * ro/nosuid/nodev/noexec flags (MNT_LOCK_*), so a less privileged owner cannot unmount, move or loosen what covers
 * something the old owner's mounts hide. */
struct mnt_namespace* mntns_copy(struct mnt_namespace* from, struct user_namespace* owner, int* error) {
    static const struct { const char *path, *type, *options; uint64_t flags; unsigned dev; } views[] = {   /* the kernel's own mounts of the initial namespace */
        {"/proc", "proc", "", MS_NOSUID | MS_NODEV | MS_NOEXEC, 7}, {"/sys", "sysfs", "", MS_NOSUID | MS_NODEV | MS_NOEXEC, 12},
        {"/sys/fs/cgroup", "cgroup2", "nsdelegate", MS_NOSUID | MS_NODEV | MS_NOEXEC, CGROUP_DEV}, {"/dev", "devtmpfs", "", MS_NOSUID, 9},
        {"/dev/pts", "devpts", "gid=5,mode=620,ptmxmode=666", MS_NOSUID | MS_NOEXEC, 11}, {"/dev/shm", "tmpfs", "", MS_NOSUID | MS_NODEV, 10}};
    if (!from) from = &init_mntns;
    if (owner && namespace_id(owner) == 0) owner = NULL;   /* the initial user namespace */
    unsigned extra = from == &init_mntns ? sizeof(views) / sizeof(views[0]) : 0; bool lock = owner != from->owner;
    if (from->total + extra > MAX_NAMESPACE_MOUNTS || all_entries + from->total + extra > MAX_MOUNTS) { *error = -28; return NULL; }
    struct mnt_namespace* ns = (void*)arena_alloc(sizeof(*ns)); if (!ns) { *error = -12; return NULL; }
    memset(ns, 0, sizeof(*ns)); ns->references = 1; ns->inode = next_mntns_inode++; ns->tail = &ns->root;
    ns->owner = owner; if (owner) namespace_retain(owner);
    ns->root = from->root; ns->root.home = ns; ns->root.next = NULL; ns->host_copy = from->host_copy;
    if (ns->root.group && (lock || !peers(&from->root))) { ns->host_copy = from == &init_mntns && !host_shared; ns->root.master = ns->root.group; ns->root.group = 0; }
    ns->next_ns = all_namespaces; all_namespaces = ns;
    for (unsigned i = 0; i < extra; i++) {   /* they become ordinary (movable, lockable) entries */
        struct mount* v = new_entry(); if (!v) { *error = -12; mntns_put(ns); return NULL; }
        v->ops = &virtual_ops; v->virtual_mount = true; strcpy(v->subdir, views[i].path); strcpy(v->type, views[i].type); strcpy(v->source, views[i].type);
        strcpy(v->options, views[i].options); v->flags = views[i].flags; v->dev_number = views[i].dev;
        if (lock) { v->locked = true; v->lock_flags = v->flags & LOCKABLE; }
        set_path(v, views[i].path); v->above = find_in(ns, v->path); link_before(ns, v, NULL);
    }
    for (struct mount* m = from->root.next; m; m = m->next) {
        m->twin = NULL; if (m->detached) continue;
        struct mount* c = clone_entry(m); if (!c) { *error = -12; mntns_put(ns); return NULL; }
        if (lock) { c->locked = true; c->lock_flags |= m->flags & LOCKABLE; if (c->group) { c->master = c->group; c->group = 0; } }
        c->above = m->above != &from->root ? m->above->twin : extra ? find_view(ns, m->path) : &ns->root;
        m->twin = c; link_before(ns, c, NULL);
    }
    if (from->pivoted) { strcpy(ns->pivoted_from, from->pivoted_from); ns->pivoted = from->pivoted->twin; }
    if (from->rooted) ns->rooted = from->rooted->twin;
    *error = 0; return ns;
}
static const char* mntns_root(const struct mnt_namespace* ns) { return ns->rooted ? ns->rooted->path : "/"; }
/* process.c, CLONE_NEWUSER (Linux current_chrooted): a changed root forbids it, the namespace's own root after a pivot_root does not */
bool mntns_chrooted(void) { return strcmp(filesystem_path(filesystem_current(), true), mntns_root(mntns_now())) != 0; }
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
    KPATH(root, -12); strcpy(root, mntns_root(target));
    if (target != mntns_now()) filesystem_set_mntns(fs, target == &init_mntns ? NULL : mntns_get(target));
    int error; struct open_file* directory = kernel_directory_open(root, &error);
    if (!directory) { directory = kernel_directory_open("/", &error); if (!directory) return 0; }
    filesystem_set_root(fs, strcmp(root, "/") ? directory : NULL, true); filesystem_set_root(fs, directory, false);
    kernel_directory_close(directory);
    return 0;
}
/* ---- the proc/sys/dev views: a path inside a virtual mount, as the kernel path it shows (proc.c, device.c, kernel.c
 * ask before their own tables) ---- */
static bool kernel_place(const char* path) {   /* where the kernel's own files are without any view: a filesystem or file mounted there hides them ("" below) */
    return !strncmp(path, "/proc", 5) || !strncmp(path, "/sys", 4) || !strncmp(path, "/dev", 4) || !strcmp(path, "/etc/resolv.conf");
}
bool mount_virtual_active(void) { return mntns_now()->virtual_count != 0; }   /* abi3b: KPATH_VIEW (native.h) */
/* abi3b: cut to size - 1 characters: enough to see which kernel file a path leads to (device.c: names in /dev) */
const char* mount_virtual_head(const char* path, char* buffer, unsigned size) {
    if (!path || path[0] != '/') return path;
    bool kernel = kernel_place(path);
    if (!mounts || (!kernel && !mntns_now()->virtual_count)) return path;
    const char* rest = NULL; struct mount* m = mount_find(path, &rest);
    if (!m || !m->virtual_mount) return m && kernel && m->path_length > 1 ? "" : path;   /* (a mount on "/" stays unseen from below, as in Linux) */
    if (!buffer) return "";   /* (a view mounted since KPATH_VIEW: not without a buffer) */
    unsigned n = put(buffer, 0, size, m->subdir);
    if (rest[0] && n > 1) n = put(buffer, n, size, "/");   /* ("/" itself ends in one) */
    put(buffer, n, size, rest); return buffer;
}
const char* mount_virtual_path(const char* path, char* buffer) {
    const char* p = mount_virtual_head(path, buffer, FAT32_PATH_MAX);
    return buffer && p == buffer && strlen(p) == FAT32_PATH_MAX - 1 ? "" : p;   /* cut: longer than any path, nothing is there */
}
/* Linux may_open_dev: a device node opens the kernel's device only when neither its filesystem nor the mount it is reached
 * through is "nodev"; a node that a FUSE daemon answers with never does. Its own owner and mode stand for the kernel node's
 * (a container's /dev: Android's sound nodes) only where an administrator vouches for it: on the root filesystem, or on a
 * mount made by the kernel or with CAP_SYS_ADMIN. */
int mount_device_access(const char* path, const fat32_file_t* node, bool* trusted) {
    struct mount *view = mount_find(path, NULL), *sb = node->mount ? mount_by_id(node->mount) : NULL;
    *trusted = !node->mount || (sb && sb->owner == ~0U);
    if (view && (view->flags & MS_NODEV)) return -13;
    return node->mount && (!sb || !sb->ops || (sb->ops->flags & MOUNT_FUSE) || (sb->flags & MS_NODEV)) ? -13 : 0;
}
bool mount_path_nosymfollow(const char* path) { struct mount* m = mount_find(path, NULL); return m && (m->flags & MS_NOSYMFOLLOW); }   /* abi3b */
/* abi3b: atime on read and readdir (Linux touch_atime + relatime_need_update) for files of mounted filesystems that set
 * attributes: not with O_NOATIME, noatime, nodiratime for directories, a read-only mount, nor FUSE (Linux S_NOATIME: the
 * daemon keeps its times) or an overlay (it would copy the file up); with relatime (the default) only when atime is not
 * newer than mtime/ctime or older than a day; strictatime always. The root filesystem keeps noatime (its statfs says
 * ST_NOATIME): no inode write per first read there. Every read(2) of a mounted file comes here: a handle whose atime is
 * recent answers without a lookup or a refresh. */
void mount_file_accessed(const char* path, fat32_file_t* file, uint64_t open_flags) {
    if (!file->mount || (open_flags & 0x40000) || file->detached) return;
    int64_t now = (int64_t)native_realtime_ns();
#define ATIME_RECENT(f) ((f)->atime > (f)->mtime && (f)->atime > (f)->ctime && now - (f)->atime < 24LL * 3600 * 1000000000LL)
    if (!strictatime_used && ATIME_RECENT(file)) return;
    struct mount *fs = mount_by_id(file->mount), *view = fs && !fs->dead && fs->ops->setattr && fs->ops != &overlay_mount_ops && !(fs->ops->flags & MOUNT_FUSE) ? mount_find(path, NULL) : NULL;
    if (!view || view->virtual_mount || readonly(view) || readonly(fs)) return;
    uint64_t mode = view->flags;
    if ((mode & MS_NOATIME) || (file->is_dir && (mode & MS_NODIRATIME)) || mnt_refresh_file(file)) return;
    if ((!(mode & MS_STRICTATIME) && ATIME_RECENT(file)) || file->atime == now) return;
#undef ATIME_RECENT
    struct mount_attr attr; memset(&attr, 0, sizeof(attr));
    attr.valid = EXT4_ATTR_ATIME | EXT4_ATTR_CTIME; attr.atime = now; attr.ctime = file->ctime;   /* (the change time stays) */
    setattr_file(file, &attr);   /* (restores the mount layer's fields of the handle) */
}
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
/* renameat2 RENAME_EXCHANGE / RENAME_WHITEOUT on one mounted filesystem (kernel.c file_rename checked the rest) */
int mount_rename2(const char* from, const char* to, unsigned flags, fat32_file_t* moved, fat32_file_t* replaced) {
    TARGET(a, -12); TARGET(b, -12);
    if (!translate(from, &a) || !translate(to, &b) || a.virtual_path || b.virtual_path || !a.fs || a.fs != b.fs) return -18;
    if (a.root || b.root || !a.rest[0] || !b.rest[0]) return -16;
    if (readonly(a.fs) || readonly(a.m) || readonly(b.m)) return -30;
    if (a.fs->dead) return -5;
    memset(moved, 0, sizeof(*moved)); memset(replaced, 0, sizeof(*replaced)); a.fs->pins++;
    int e = a.fs->ops->rename(a.fs, a.rest, b.rest, flags, moved, replaced);
    if (!e) { stamp(a.fs, moved, NULL); if (replaced->ino || replaced->detached) stamp(a.fs, replaced, NULL); }
    unpin(a.fs); return e;
}
/* ---- overlay.c: its layers are directories of other filesystems ---- */
void mount_stamp(struct mount* fs, fat32_file_t* f) { stamp(fs, f, NULL); }
/* path (internal, canonical) as (the filesystem instance or NULL for the root filesystem, the path inside it) */
int mount_resolve_layer(const char* path, struct mount** fs, char* rest) {   /* rest: a path buffer */
    TARGET(t, -12);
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
    TARGET(t, -12);
    if (!translate(path, &t) || t.virtual_path || t.fs != m) return 0;
    if (readonly(m) || readonly(t.m)) return -30;
    m->pins++; int e = m->ops->open(m, t.rest, entry, flags);
    if (!e) stamp(m, entry, t.root ? t.name : NULL);
    unpin(m); return e;
}
