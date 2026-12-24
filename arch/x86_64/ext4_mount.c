/* ext4 volumes beside the root: `mount -t ext4`, /etc/fstab ext4 lines (the games disk at /games).
 *
 * The ext4 driver (ext4.c, ext4_journal.c) keeps exactly one volume in file-scope state, and that volume is the root
 * filesystem. This file compiles the driver a second time (ext4_second.h renames its external names) as one
 * translation unit together with the glue below, which gives the copy its own device seam (the partition of the
 * mount) and presents it to mount.c as the filesystem type "ext4": journal replay at mount, ordered-metadata
 * journaling, files beyond 4 GiB, symbolic and hard links, owners and modes, checked by the mount layer
 * (MOUNT_POSIX). The root driver's code and state are not touched; an ext4 root and an ext4 volume beside it work
 * together.
 *
 * Limits, on purpose: ONE ext4 volume beside the root at a time (a second mount fails with EBUSY: there is one
 * extra instance), no user mounts (CAP_SYS_ADMIN or /etc/fstab). Extended attributes as on the ext4 root (the
 * Android disk's /data needs user.* and POSIX ACLs).
 * The instance's cache (32 MiB with 1.5 GiB of RAM or more) is allocated at the first mount and kept; each mount
 * starts from a fully reset state, so unmounting and mounting again - also another volume, also after a failed mount
 * or a volume that went read-only on an error - is safe.
 * Everything here runs under the kernel's filesystem serialization (big lock + block_io_barrier), like the root. */
#include "ext4_second.h"
#include "ext4.c"
#include "ext4_journal.c"
#include "mount.h"
#include "blockdev.h"

static struct mount* x4m_mount_of;            /* the mount that uses the instance; NULL: free */
static const struct block_partition* x4m_part;
static uint64_t x4m_group_bytes;              /* size of the `groups` allocation of the last mount */
static bool x4m_forced_ro;                    /* the driver itself made the volume read-only at mount (error flag, unknown feature) */

/* ---- device seam of this instance (ext4_dev.c is the root's) ---- */
static bool x4m_range(uint64_t block, uint32_t count, uint64_t* sector, uint64_t* n) {
    uint64_t sectors = x4m_part ? block_part_sectors(x4m_part) : 0;
    *sector = block * EXT4_SECTORS_PER_BLOCK; *n = (uint64_t)count * EXT4_SECTORS_PER_BLOCK;
    return block < (1ULL << 56) && *sector < sectors && *n <= sectors - *sector && *n <= 0xFFFFFFFFULL;
}
bool ext4_dev_find(void) {
    static uint8_t probe[1024];
    return x4m_part && !x4m_part->dev->removed && block_part_sectors(x4m_part) > 2048 &&
           block_part_read(x4m_part, 2, 2, probe) == 0 && le16(probe + SB_MAGIC) == 0xEF53;
}
uint64_t ext4_dev_sectors(void) { return x4m_part ? block_part_sectors(x4m_part) : 0; }
int ext4_dev_read(uint64_t block, uint32_t count, void* buffer) {
    uint64_t sector, n; if (!count) return 0;
    if (!x4m_range(block, count, &sector, &n)) return -E_IO;
    return block_part_read(x4m_part, sector, (uint32_t)n, buffer) < 0 ? -E_IO : 0;
}
int ext4_dev_write(uint64_t block, uint32_t count, const void* buffer) {
    uint64_t sector, n; if (!count) return 0;
    if (!x4m_range(block, count, &sector, &n) || x4m_part->dev->read_only) return -E_IO;
    return block_part_write(x4m_part, sector, (uint32_t)n, buffer) < 0 ? -E_IO : 0;
}
int ext4_dev_flush(void) { return x4m_part && block_flush(x4m_part->dev) < 0 ? -E_IO : 0; }
const struct block_partition* ext4_dev_partition(void) { return x4m_part; }
bool ext4_dev_readonly(void) { return x4m_part && x4m_part->dev->read_only; }

/* ---- a mount starts from nothing: no cached block, no transaction, no name, no deferred free of an earlier one ---- */
static void x4m_reset(void) {
    if (groups) { arena_free((uint64_t)groups, x4m_group_bytes); ext4.mount_pages -= (x4m_group_bytes + 4095) / 4096; groups = NULL; }
    if (dcache) memset(dcache, 0, (uint64_t)DCACHE_SLOTS * sizeof(struct dentry));
    pfree_count = 0; quarantine_count = quarantine_committed = 0; orphan_head_cache = 0; fail_logged = false;
    if (buffers) {
        for (unsigned i = 0; i < hash_size; i++) hash_heads[i] = NULL;
        lru.lru_next = lru.lru_prev = &lru;
        for (unsigned i = 0; i < buffer_count; i++) {
            uint8_t* data = buffers[i].data;
            memset(&buffers[i], 0, sizeof(buffers[i])); buffers[i].data = data; buffers[i].block = ~0ULL;
            lru_front(&buffers[i]);
        }
        txn_limit = buffer_count / 2;
    }
    txn_head = NULL; txn_count = txn_depth = 0; committing = false; ckpt_count = ckpt_live = 0; revoke_count = 0;
    memset(&jnl, 0, sizeof(jnl));
    ext4.mounted = false;
}
static void x4m_say(const char* what, const struct mount* m, int error) {
    vga_print("[64] EXT4 "); vga_print(what); vga_print(" "); vga_print(m->source); vga_print(" at "); vga_print(m->path);
    if (error) { char n[24]; number64((uint64_t)-error, n); vga_print(" errno="); vga_print(n); }
    vga_print("\n");
}
/* Mount options: the per-mount flags are the mount layer's; of ext4's own, the ones that change nothing here are
 * accepted (fstab lines written for Linux keep working), anything else is EINVAL as on Linux. */
static int x4m_options(char* options) {
    static const char* const accepted[] = {"errors", "data", "commit", "barrier", "nobarrier", "discard", "nodiscard", "user_xattr",
        "nouser_xattr", "acl", "noacl", "journal_checksum", "delalloc", "nodelalloc", "auto_da_alloc", "noauto_da_alloc", "stripe",
        "init_itable", "noinit_itable", "lazytime", "nolazytime", "quota", "noquota", "grpid", "nogrpid", "bsdgroups", "sysvgroups"};
    char key[64], value[160]; char* cursor = options;
    while (mount_option(&cursor, key, sizeof(key), value, sizeof(value))) {
        bool known = false;
        for (unsigned i = 0; i < sizeof(accepted) / sizeof(*accepted); i++) if (!strcmp(key, accepted[i])) known = true;
        if (!known) return -22;
        if (!strcmp(key, "errors") && strcmp(value, "remount-ro") && strcmp(value, "continue")) return -22;   /* never "panic" */
        if (!strcmp(key, "data") && strcmp(value, "ordered")) return -22;                                      /* the only journaling mode */
    }
    return 0;
}
static int x4m_mount(struct mount* m, char* options) {
    if (x4m_mount_of) return -16;                       /* one ext4 volume beside the root */
    int error = x4m_options(options); if (error) return error;
    if (!m->part) return -15;
    x4m_part = m->part; x4m_reset();
    error = ext4_mount();
    x4m_group_bytes = groups ? (uint64_t)ext4.groups * sizeof(struct group) : 0;
    if (error || !ext4.mounted) {
        if (!error) error = -E_IO;
        if (error == -E_NOENT || error == -E_FSCORRUPT) error = error == -E_NOENT ? -22 : -117;   /* not ext4: EINVAL; damaged: EUCLEAN */
        x4m_say("cannot mount", m, error);
        x4m_reset(); x4m_part = NULL;
        return error;
    }
    /* A read-only mount of a writable volume: the journal was replayed and orphans were processed above (as Linux
     * does without "noload"); what that wrote is made durable, then nothing more is written. */
    x4m_forced_ro = ext4.readonly;
    if ((m->flags & MS_RDONLY) && !ext4.readonly) { if (ext4_unmount_clean()) x4m_say("could not settle the read-only mount of", m, -E_IO); ext4.readonly = true; }
    /* The mount layer decides by its flags whether a write may enter the page cache: a volume the driver holds
     * read-only must say so, or writes are accepted, never written back and kept in memory. */
    if (ext4.readonly) m->flags |= MS_RDONLY;
    x4m_mount_of = m; m->sb = &ext4;
    strcpy(m->options, "errors=remount-ro");
    return 0;
}
static int x4m_unmount(struct mount* m, bool force) {
    (void)force;
    if (x4m_mount_of != m) return 0;
    /* commit, checkpoint, mark the volume clean; a removed or failed device keeps its journal for the next mount */
    int error = x4m_part->dev->removed ? -E_IO : ext4_unmount_clean();
    if (error) x4m_say("unclean unmount (the journal is replayed at the next mount) of", m, error);
    x4m_reset(); x4m_mount_of = NULL; x4m_part = NULL; m->sb = NULL;
    return 0;
}
static bool x4m_is(const struct mount* m) { return x4m_mount_of == m && ext4.mounted; }
static int x4m_sync(struct mount* m) { return x4m_is(m) ? ext4_sync() : 0; }
static int x4m_statfs(struct mount* m, struct mount_statfs* s) {
    struct ext4_volume v; if (!x4m_is(m)) return -E_IO;
    int error = ext4_statfs(&v); if (error) return error;
    s->type = 0xEF53; s->block_size = v.block_size; s->blocks = v.blocks; s->free = s->available = v.free_blocks;
    s->files = v.files; s->free_files = v.free_files; s->name_max = 255; s->fsid[0] = v.fsid[0]; s->fsid[1] = v.fsid[1];
    return 0;
}
static int x4m_remount(struct mount* m, uint64_t flags, char* options) {
    if (!x4m_is(m)) return -E_IO;
    int error = x4m_options(options); if (error) return error;
    if (flags & MS_RDONLY) {
        if (!ext4.readonly) { if ((error = ext4_unmount_clean())) return error; ext4.readonly = true; }
        return 0;
    }
    if (x4m_forced_ro || ext4.errors || x4m_part->dev->read_only) return -30;   /* a volume that failed, or that the driver cannot write, stays read-only */
    ext4.readonly = false;
    return 0;
}
/* Paths: the mount layer's are relative to the mount root ("" = the root), the driver's absolute. */
static bool x4m_path(const char* rest, char* out) {
    unsigned n = strlen(rest);
    if (n + 2 > FAT32_PATH_MAX) return false;
    out[0] = '/'; memcpy(out + 1, rest, n + 1);
    return true;
}
static int x4m_lookup(struct mount* m, const char* rest, fat32_file_t* out) {
    KPATH(path, -E_NOMEM); if (!x4m_is(m)) return -E_IO;
    if (!x4m_path(rest, path)) return -E_NAMETOOLONG;
    return ext4_lookup(path, out);
}
static int x4m_refresh(struct mount* m, fat32_file_t* file) { return x4m_is(m) ? ext4_refresh(file) : -E_IO; }
static int64_t x4m_read(struct mount* m, fat32_file_t* file, uint64_t offset, uint64_t length, void* buffer) {
    return x4m_is(m) ? ext4_read(file, offset, length, buffer) : -E_IO;
}
/* "No space" while blocks freed a moment ago still wait in the journal: the driver keeps blocks freed by a
 * transaction unallocatable until that transaction is checkpointed (it reports them as free meanwhile). A program
 * that deletes a file and writes another one must not see a full disk for the 30 s until the idle checkpoint:
 * commit and checkpoint now, and the caller tries once more. */
static bool x4m_reclaim(void) {
    if (ext4.readonly || (!ext4.pending_free && !quarantine_count && !pfree_count)) return false;
    return !ext4_sync() && !ext4_checkpoint();
}
/* All of the range or an error: the page cache takes a short count for an I/O error, and the part that did not fit
 * is "no space", not that. What was written stays written (the pages stay dirty and are written again). */
static int64_t x4m_write(struct mount* m, fat32_file_t* file, uint64_t offset, uint64_t length, const void* buffer) {
    if (!x4m_is(m)) return -E_IO;
    uint64_t done = 0; bool reclaimed = false;
    while (done < length) {
        int64_t r = ext4_write(file, offset + done, length - done, (const uint8_t*)buffer + done);
        if (r > 0) { done += (uint64_t)r; continue; }
        if (r == -E_NOSPC && !reclaimed && x4m_reclaim()) { reclaimed = true; continue; }
        return r < 0 ? r : -E_IO;
    }
    return (int64_t)done;
}
static int x4m_truncate(struct mount* m, fat32_file_t* file, uint64_t size) { return x4m_is(m) ? ext4_truncate(file, size) : -E_IO; }
static int x4m_readdir(struct mount* m, const fat32_file_t* dir, uint64_t* cookie, fat32_file_t* out) {
    return x4m_is(m) ? ext4_read_dir(dir, cookie, out) : -E_IO;
}
static int x4m_create(struct mount* m, const char* rest, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t rdev, const char* target, fat32_file_t* out) {
    KPATH(path, -E_NOMEM); if (!x4m_is(m)) return -E_IO;
    if (!x4m_path(rest, path)) return -E_NAMETOOLONG;
    int error = ext4_create(path, mode, uid, gid, rdev, target, out);
    if (error == -E_NOSPC && x4m_reclaim()) error = ext4_create(path, mode, uid, gid, rdev, target, out);
    return error;
}
static int x4m_unlink(struct mount* m, const char* rest, int directory, fat32_file_t* victim) {
    KPATH(path, -E_NOMEM); if (!x4m_is(m)) return -E_IO;
    if (!x4m_path(rest, path)) return -E_NAMETOOLONG;
    return ext4_unlink(path, directory, victim);
}
static int x4m_release(struct mount* m, fat32_file_t* file) { return x4m_is(m) ? ext4_release(file) : 0; }
static int x4m_rename(struct mount* m, const char* from, const char* to, unsigned flags, fat32_file_t* moved, fat32_file_t* replaced) {
    KPATH(a, -E_NOMEM); KPATH(b, -E_NOMEM); if (!x4m_is(m)) return -E_IO;
    if (!x4m_path(from, a) || !x4m_path(to, b)) return -E_NAMETOOLONG;
    int error;
    for (bool again = false;; again = true) {   /* abi3b: RENAME_EXCHANGE and RENAME_WHITEOUT too (other flags: EINVAL) */
        error = flags & ~1u ? ext4_rename2(a, b, flags, mount_current_uid(), mount_current_gid(), moved, replaced) : ext4_rename(a, b, flags & 1u, moved, replaced);
        if (error != -E_NOSPC || again || !x4m_reclaim()) return error;
    }
}
static int x4m_link(struct mount* m, fat32_file_t* file, const char* rest) {
    KPATH(path, -E_NOMEM); if (!x4m_is(m)) return -E_IO;
    if (!x4m_path(rest, path)) return -E_NAMETOOLONG;
    int error = ext4_link(file, path);
    if (error == -E_NOSPC && x4m_reclaim()) error = ext4_link(file, path);
    return error;
}
static int x4m_setattr(struct mount* m, fat32_file_t* file, const struct mount_attr* attr) {
    if (!x4m_is(m)) return -E_IO;
    if (attr->valid & MOUNT_ATTR_SIZE) { int error = ext4_truncate(file, attr->size); if (error) return error; }
    struct ext4_attr a = {.valid = attr->valid & (EXT4_ATTR_MODE | EXT4_ATTR_UID | EXT4_ATTR_GID | EXT4_ATTR_ATIME | EXT4_ATTR_MTIME | EXT4_ATTR_CTIME | EXT4_ATTR_FLAGS),
                          .mode = attr->mode, .uid = attr->uid, .gid = attr->gid, .atime = attr->atime, .mtime = attr->mtime, .ctime = attr->ctime, .iflags = attr->iflags};
    return a.valid ? ext4_setattr(file, &a) : 0;
}
static int x4m_fsync(struct mount* m, fat32_file_t* file) { (void)file; return x4m_sync(m); }
static int x4m_fallocate(struct mount* m, fat32_file_t* file, unsigned mode, uint64_t offset, uint64_t length) {
    if (!x4m_is(m)) return -E_IO;
    int error = ext4_fallocate(file, mode, offset, length);
    if (error == -E_NOSPC && x4m_reclaim()) error = ext4_fallocate(file, mode, offset, length);
    return error;
}
/* extended attributes (ext4.c: user., trusted., security., POSIX ACLs) - vfs.c do_xattr checks the caller first.
 * op: 0 get, 1 set, 2 list (flags != 0: trusted.* listed too), 3 remove (mount.c mnt_file_xattr) */
static int64_t x4m_xattr(struct mount* m, fat32_file_t* file, unsigned op, const char* name, void* value, uint64_t size, unsigned flags) {
    if (!x4m_is(m)) return -E_IO;
    uint32_t room = size > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)size;
    if (op == 0) return ext4_xattr_get(file, name, value, room);
    if (op == 1) return ext4_xattr_set(file, name, value, room, (int)flags);
    if (op == 2) return ext4_xattr_list(file, value, room, flags != 0);
    if (op == 3) return ext4_xattr_set(file, name, NULL, 0, 0);
    return -E_INVAL;
}
const struct mount_ops ext4_mount_ops = {
    .name = "ext4", .flags = MOUNT_NEEDS_BLOCK | MOUNT_POSIX,
    .mount = x4m_mount, .unmount = x4m_unmount, .sync = x4m_sync, .statfs = x4m_statfs, .remount = x4m_remount,
    .lookup = x4m_lookup, .refresh = x4m_refresh, .read = x4m_read, .write = x4m_write, .truncate = x4m_truncate, .readdir = x4m_readdir,
    .create = x4m_create, .unlink = x4m_unlink, .release = x4m_release, .rename = x4m_rename, .link = x4m_link, .setattr = x4m_setattr,
    .fsync = x4m_fsync, .fallocate = x4m_fallocate, .xattr = x4m_xattr, .max_file_size = EXT4_MAX_FILE_SIZE,
};
/* mount.c mnt_commit_poll: the periodic commit (5 s) and checkpoint (30 s idle) of this instance, as the root's */
void ext4_mount_poll(void) {
    if (!x4m_mount_of) return;
    ext4_poll();
    if (ext4.readonly) x4m_mount_of->flags |= MS_RDONLY;   /* it failed meanwhile (ext4_fail): no more writes into the page cache */
}
uint64_t ext4_mount_next_event(uint64_t now) { return x4m_mount_of ? ext4_next_event(now) : ~0ULL; }
