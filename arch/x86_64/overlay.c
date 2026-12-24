/* overlayfs (mount -t overlay): a merged view of read-only lower directories under an optional writable upper
 * directory, with Linux's on-disk conventions (whiteouts, opaque directories, workdir) so container runtimes,
 * bubblewrap and podman find what they expect.
 *
 * Options: lowerdir=A:B:C (top first; "\:", "\," and "\\" escape), lowerdir+=D (one more below, as Linux 6.8's
 * fsconfig), upperdir=, workdir= (on the upper's filesystem, neither inside the other, else EINVAL), userxattr (the
 * markers are user.overlay.* instead of trusted.overlay.*: unprivileged mounts), volatile (no syncs); accepted as the
 * Linux defaults this driver implements: redirect_dir=off|nofollow|follow|on, index=off, metacopy=off, xino=off|auto|on,
 * nfs_export=off, uuid=null|off|on|auto, default_permissions; metacopy=on, index=on, nfs_export=on and anything else:
 * EINVAL. Without upperdir the mount is read-only and needs two lower directories (Linux).
 * Layers: directories on whatever the mount table resolves them to (the root filesystem - ext4 or FAT32 -, tmpfs, vfat,
 * FUSE, ...); the upper must be POSIX (the ext4 root or tmpfs). At most 64 layers; an overlay is not a layer (EINVAL);
 * layers inside one another (lower/lower, upper or workdir/lower) are ELOOP, as Linux.
 * Semantics (Linux with redirect_dir=off, index=off, xino=off):
 *   lookup     per component through the parent's layer stack: a whiteout (char 0:0) hides the name below it, an opaque
 *              directory (xattr <prefix>overlay.opaque="y"; where it cannot be stored - no xattrs, or the ext4 inode body
 *              is full - a ".wh..wh..opq" entry in it) ends the merge, a non-directory ends it too.
 *   readdir    merged: every layer of the stack, names deduplicated top first, whiteouts and markers hidden; one
 *              snapshot per listing (the cookies carry its generation, so concurrent listings keep their own).
 *   copy-up    on open for writing, truncate, setattr (chmod/chown/utimes), xattr changes, fallocate and link: the
 *              parents become upper directories (modes, owners, times, xattrs), then the object is built in
 *              workdir/work and renamed into place (data, symlink target or device number, xattrs, times).
 *   remove     the upper entry goes; a whiteout is left where a lower layer has the name; rmdir needs the merged
 *              directory empty (ENOTEMPTY) and removes the upper whiteouts with it.
 *   create     over a whiteout replaces it; a directory created so is opaque.
 *   rename     non-directories (copied up first); directories only when they are upper-only (else EXDEV, as Linux
 *              with redirect_dir=off: mv copies); RENAME_NOREPLACE, RENAME_EXCHANGE; RENAME_WHITEOUT is EINVAL.
 *   inodes     st_dev is the overlay's, st_ino a number per (layer, inode) for the mount's life, kept across copy-up.
 *   page cache an overlay file shares the page cache of its real file (mount_ops.cache): data written to a layer
 *              before the mount and data written through the overlay are one copy.
 *   xattrs     those of the real file; the private prefix (trusted.overlay.*, user.overlay.* with userxattr) is hidden.
 * Changing the layers behind the overlay's back is undefined, as on Linux. Locking: the big kernel lock. */
#define MOUNT_IMPLEMENTATION
#include "native.h"
#include "mount.h"
#include "ext4.h"
#include "../../kernel/string.h"

#define S_IFMT 0170000
#define S_IFDIR 0040000
#define S_IFREG 0100000
#define S_IFLNK 0120000
#define S_IFCHR 0020000
#define S_IFBLK 0060000
#define S_IFIFO 0010000
#define S_IFSOCK 0140000
#define LAYERS 64
#define OHASH 1024
#define SNAPS 8
#define STACKS 64
#define OPQ ".wh..wh..opq"
#define OVL_MAGIC 0x794C7630ULL

void mount_stamp(struct mount* fs, fat32_file_t* f);
int mount_resolve_layer(const char* path, struct mount** fs, char* rest);
void mount_layer_get(struct mount* fs);
void mount_layer_put(struct mount* fs);
int kernel_path_at(uint64_t directory, char* path, bool follow, struct open_file** bound);
struct memory_file* memory_file_disk_cache(const fat32_file_t* disk);
extern const struct mount_ops overlay_mount_ops;

struct layer { struct mount* fs; char* base; };   /* fs NULL: the root filesystem, base absolute ("" = "/") */
struct onode {                                     /* an overlay inode: st_ino for one (layer, real inode) */
    struct onode *ino_next, *key_next;
    uint64_t key; uint32_t ino; uint16_t layer; bool keyed;
    char* path;                                    /* its overlay path (the latest lookup), "" for the root */
    fat32_file_t* pinned;                          /* removed from the view while open: its real file */
};
struct snap { uint32_t dir, gen, count, bytes, capacity, cursor_index, cursor_offset; uint64_t clock; uint8_t* data; };
struct stack { char* path; uint64_t mask, clock; };
struct ovl {
    unsigned count;                                /* layers: [0] the upper when `upper`, then the lowers top first */
    bool upper, userxattr, volatile_mode;
    struct layer layer[LAYERS], work;
    uint32_t uid, gid, next_ino, snap_gen, temp;
    unsigned id;                                   /* the mount id (handles carry it) */
    uint64_t clock;
    struct onode* by_ino[OHASH];
    struct onode* by_key[OHASH];
    struct snap snaps[SNAPS];
    struct stack stacks[STACKS];
    char opaque_name[32];
};
struct res {                                       /* a name resolved through a parent's stack */
    bool found, lower_top, lower_below, upper_whiteout;
    unsigned top; uint64_t stack;
    fat32_file_t real;
};
#define UPPER(o, i) ((o)->upper && (i) == 0)

static char* dup(const char* s) { unsigned n = strlen(s) + 1; char* d = kalloc(n); if (d) memcpy(d, s, n); return d; }
static void drop(char* s) { if (s) kfree(s, strlen(s) + 1); }
static const char* leaf_of(const char* rel) { const char* l = rel + strlen(rel); while (l > rel && l[-1] != '/') l--; return l; }
static void parent_of(const char* rel, char* out) {
    strcpy(out, rel); unsigned n = strlen(out);
    while (n && out[n - 1] != '/') n--;
    out[n ? n - 1 : 0] = 0;
}
static int join(const char* a, const char* b, char* out) {   /* overlay paths: "" is the root */
    if (strlen(a) + 1 + strlen(b) >= FAT32_PATH_MAX) return -36;
    strcpy(out, a); if (a[0] && b[0]) strcat(out, "/"); strcat(out, b); return 0;
}
static uint64_t all_layers(const struct ovl* o) { return o->count >= 64 ? ~0ULL : (1ULL << o->count) - 1; }
static bool private_name(const struct ovl* o, const char* name) {
    return !strncmp(name, "trusted.overlay.", 16) || (o->userxattr && !strncmp(name, "user.overlay.", 13));
}

/* ---- the real filesystems ---- */
static int rpath(const struct layer* l, const char* rel, char* out) {
    unsigned b = strlen(l->base), r = strlen(rel);
    if (b + 2 + r >= FAT32_PATH_MAX) return -36;
    strcpy(out, l->base);
    if (r) { if (b || !l->fs) strcat(out, "/"); strcat(out, rel); }
    if (!l->fs && !out[0]) strcpy(out, "/");
    return 0;
}
static struct mount* fs_of(const fat32_file_t* real) { return real->mount ? mount_superblock(mount_by_id(real->mount)) : NULL; }
static int r_lookup(const struct layer* l, const char* rel, fat32_file_t* out) {
    KPATH(p, -12); int e = rpath(l, rel, p); if (e) return e;
    memset(out, 0, sizeof(*out));
    if (l->fs) {
        if (l->fs->dead) return -5;
        if ((e = l->fs->ops->lookup(l->fs, p, out))) return e;
        mount_stamp(l->fs, out); return 0;
    }
    if (disk_posix()) { e = ext4_lookup(p, out); if (!e) out->mount = 0; return e; }
    e = disk_lookup_status(p, out); if (!e) { out->mount = 0; kernel_fat_owner(p, out); }
    return e;
}
static int r_refresh(fat32_file_t* real) {
    if (real->mount) {
        struct mount* fs = fs_of(real); if (!fs || fs->dead) return -5;
        if (!fs->ops->refresh || real->detached) return 0;
        int e = fs->ops->refresh(fs, real); if (!e) mount_stamp(fs, real);
        return e;
    }
    if (real->detached) return 0;
    if (disk_posix()) return ext4_refresh(real);
    return disk_refresh_file(real) ? -5 : 0;   /* (a FAT32 entry has no owner or mode: they stay as r_lookup set them) */
}
/* What programs wrote may be in the page cache only, and the inode on the disk still has the size and times from before: on disk first, then ask again. */
static int r_settle(fat32_file_t* real) {
    struct memory_file* cache = (real->mode & S_IFMT) == S_IFREG ? memory_file_disk_find(real) : NULL; if (!cache) return 0;
    memory_file_retain(cache); int e = memory_file_sync(cache, 0, ~0ULL); memory_file_release(cache);
    return e ? e : r_refresh(real);
}
static int64_t r_read(fat32_file_t* real, uint64_t offset, uint64_t length, void* buffer) {
    struct memory_file* cache = memory_file_disk_find(real);
    if (cache && (cache->dirty_pages || cache->metadata_dirty)) { int e = r_settle(real); if (e) return e; }
    if (real->mount) {
        struct mount* fs = fs_of(real); if (!fs || fs->dead) return -5;
        return fs->ops->read(fs, real, offset, length, buffer);
    }
    int32_t n = disk_read_file(real, offset, length > 0x7FFFFFFFULL ? 0x7FFFFFFFULL : length, buffer);
    return n < 0 ? -5 : n;
}
static int64_t r_write(fat32_file_t* real, uint64_t offset, uint64_t length, const void* buffer) {
    if (real->mount) {
        struct mount* fs = fs_of(real); if (!fs || fs->dead) return -5;
        int64_t n = fs->ops->write(fs, real, offset, length, buffer); mount_stamp(fs, real);   /* drivers refill the handle */
        return n;
    }
    return ext4_write(real, offset, length, buffer);
}
static int r_truncate(fat32_file_t* real, uint64_t size) {
    if (real->mount) {
        struct mount* fs = fs_of(real); if (!fs || fs->dead) return -5;
        int e = fs->ops->truncate(fs, real, size); mount_stamp(fs, real);
        return e;
    }
    return ext4_truncate(real, size);
}
static int r_readdir(fat32_file_t* dir, uint64_t* cookie, fat32_file_t* out) {
    memset(out, 0, sizeof(*out));
    if (dir->mount) {
        struct mount* fs = fs_of(dir); if (!fs || fs->dead) return -5;
        int r = fs->ops->readdir(fs, dir, cookie, out); if (r > 0) mount_stamp(fs, out);
        return r;
    }
    if (disk_posix()) { int r = ext4_read_dir(dir, cookie, out); if (r > 0) out->mount = 0; return r; }
    int r = disk_read_dir_at(dir, cookie, out); if (r > 0) { out->mount = 0; kernel_fat_owner("/", out); }   /* (only the type is used) */
    return r;
}
static int r_setattr(fat32_file_t* real, const struct mount_attr* a) {
    if (real->mount) {
        struct mount* fs = fs_of(real); if (!fs || fs->dead) return -5;
        if (!fs->ops->setattr) return -1;
        int e = fs->ops->setattr(fs, real, a); if (!e) mount_stamp(fs, real);
        return e;
    }
    if (a->valid & MOUNT_ATTR_SIZE) { int e = ext4_truncate(real, a->size); if (e) return e; }
    struct ext4_attr x = {.valid = a->valid & 63u, .mode = a->mode, .uid = a->uid, .gid = a->gid, .atime = a->atime, .mtime = a->mtime, .ctime = a->ctime};
    return x.valid ? ext4_setattr(real, &x) : 0;
}
/* op as in mount.h; a list with flags != 0 has the trusted.* names too */
static int64_t r_xattr(fat32_file_t* real, unsigned op, const char* name, void* value, uint64_t size, unsigned flags) {
    if (!real->mount) {   /* the ext4 root volume (ext4.c); FAT has none */
        if (!disk_posix()) return -95;
        if (op == 0) return ext4_xattr_get(real, name, value, (uint32_t)size);
        if (op == 2) { int n = ext4_xattr_list(real, value, (uint32_t)size, flags != 0); return size && n > (int64_t)size ? -34 : n; }
        return ext4_xattr_set(real, name, op == 1 ? (size ? value : "") : NULL, op == 1 ? (uint32_t)size : 0, (int)flags);
    }
    struct mount* fs = fs_of(real); if (!fs || fs->dead) return -5;
    if (!fs->ops->xattr) return -95;
    return fs->ops->xattr(fs, real, op, name, value, size, flags);
}
static void r_release(fat32_file_t* real) {
    if (real->mount) { struct mount* fs = fs_of(real); if (fs && !fs->dead && fs->ops->release) fs->ops->release(fs, real); return; }
    if (disk_posix()) ext4_release(real);
}
static int r_create(const struct layer* l, const char* rel, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t rdev, const char* target, fat32_file_t* out) {
    KPATH(p, -12); int e = rpath(l, rel, p); if (e) return e;
    memset(out, 0, sizeof(*out));
    if (l->fs) { if ((e = l->fs->ops->create(l->fs, p, mode, uid, gid, rdev, target, out))) return e; mount_stamp(l->fs, out); return 0; }
    return ext4_create(p, mode, uid, gid, rdev, target, out);
}
static int r_unlink(const struct layer* l, const char* rel, int directory, fat32_file_t* victim) {
    KPATH(p, -12); int e = rpath(l, rel, p); if (e) return e;
    memset(victim, 0, sizeof(*victim));
    if (l->fs) { if ((e = l->fs->ops->unlink(l->fs, p, directory, victim))) return e; mount_stamp(l->fs, victim); return 0; }
    return ext4_unlink(p, directory, victim);
}
static int r_remove(const struct layer* l, const char* rel, int directory) {   /* an object nobody holds (whiteouts, temporaries) */
    fat32_file_t gone; int e = r_unlink(l, rel, directory, &gone); if (!e && gone.detached) r_release(&gone);
    return e == -2 ? 0 : e;
}
static int r_rename(const struct layer* la, const char* a, const struct layer* lb, const char* b, unsigned flags, fat32_file_t* moved, fat32_file_t* replaced) {
    KPATH(pa, -12); KPATH(pb, -12); int e;
    if ((e = rpath(la, a, pa)) || (e = rpath(lb, b, pb))) return e;
    memset(moved, 0, sizeof(*moved)); memset(replaced, 0, sizeof(*replaced));
    if (la->fs) {
        if ((e = la->fs->ops->rename(la->fs, pa, pb, flags, moved, replaced))) return e;
        mount_stamp(la->fs, moved);
        if (replaced->ino || replaced->first) mount_stamp(la->fs, replaced);
        return 0;
    }
    if (flags == 2) return ext4_rename2(pa, pb, 2, 0, 0, moved, replaced);   /* abi3b: the ext4 root exchanges in one step */
    if (flags & ~1u) return -22;
    return ext4_rename(pa, pb, flags & 1, moved, replaced);
}
/* abi3b: a rename in the upper layer that leaves a whiteout at the old name in the same step (Linux ovl_rename with
 * RENAME_WHITEOUT). -EINVAL or -EOPNOTSUPP from an upper without it: the caller renames, then creates the whiteout. */
static int r_rename_whiteout(const struct layer* l, const char* a, const char* b, unsigned flags, uint32_t uid, uint32_t gid, fat32_file_t* moved, fat32_file_t* replaced) {
    if (l->fs) return r_rename(l, a, l, b, (flags & 1) | 4, moved, replaced);
    KPATH(pa, -12); KPATH(pb, -12); int e;
    if ((e = rpath(l, a, pa)) || (e = rpath(l, b, pb))) return e;
    memset(moved, 0, sizeof(*moved));
    return ext4_rename2(pa, pb, (flags & 1) | 4, uid, gid, moved, replaced);
}
static int r_link(fat32_file_t* real, const struct layer* l, const char* rel) {
    KPATH(p, -12); int e = rpath(l, rel, p); if (e) return e;
    if (l->fs) { if (!l->fs->ops->link) return -1; e = l->fs->ops->link(l->fs, real, p); mount_stamp(l->fs, real); return e; }
    return ext4_link(real, p);
}
static bool whiteout(const fat32_file_t* x) { return (x->mode & S_IFMT) == S_IFCHR && x->rdev == 0; }
static uint64_t real_id(const fat32_file_t* x) { return x->native_ino ? x->native_ino : x->ino ? x->ino : disk_inode_id(x); }

/* ---- overlay inodes ---- */
static unsigned key_hash(unsigned layer, uint64_t id) { return (unsigned)((id ^ (id >> 21) ^ ((uint64_t)layer * 0x9E3779B9ULL)) % OHASH); }
static struct onode* by_ino(struct ovl* o, uint32_t ino) {
    for (struct onode* n = o->by_ino[ino % OHASH]; n; n = n->ino_next) if (n->ino == ino) return n;
    return NULL;
}
static void key_unlink(struct ovl* o, struct onode* n) {
    if (!n->keyed) return;
    for (struct onode** link = &o->by_key[key_hash(n->layer, n->key)]; *link; link = &(*link)->key_next)
        if (*link == n) { *link = n->key_next; break; }
    n->keyed = false;
}
static void key_link(struct ovl* o, struct onode* n, unsigned layer, uint64_t id) {
    key_unlink(o, n);
    n->layer = (uint16_t)layer; n->key = id; unsigned h = key_hash(layer, id);
    n->key_next = o->by_key[h]; o->by_key[h] = n; n->keyed = true;
}
static void set_path(struct onode* n, const char* path) {
    if (n->path && !strcmp(n->path, path)) return;
    char* copy = dup(path); if (!copy) return;   /* out of memory: the old path stays */
    drop(n->path); n->path = copy;
}
static struct onode* onode_for(struct ovl* o, unsigned layer, const fat32_file_t* real, const char* path) {
    uint64_t id = real_id(real);
    for (struct onode* n = o->by_key[key_hash(layer, id)]; n; n = n->key_next)
        if (n->layer == layer && n->key == id) { set_path(n, path); return n; }
    struct onode* n = kalloc(sizeof(*n)); if (!n) return NULL;
    memset(n, 0, sizeof(*n));
    n->path = dup(path); if (!n->path) { kfree(n, sizeof(*n)); return NULL; }
    n->ino = o->next_ino++; if (!o->next_ino) o->next_ino = 2;
    n->ino_next = o->by_ino[n->ino % OHASH]; o->by_ino[n->ino % OHASH] = n;
    key_link(o, n, layer, id);
    return n;
}
static void onode_free(struct ovl* o, struct onode* n) {
    key_unlink(o, n);
    for (struct onode** link = &o->by_ino[n->ino % OHASH]; *link; link = &(*link)->ino_next) if (*link == n) { *link = n->ino_next; break; }
    if (n->pinned) kfree(n->pinned, sizeof(fat32_file_t));   /* a detached real file belongs to the kernel's orphan list */
    drop(n->path); kfree(n, sizeof(*n));
}
/* A real file lost its last name while it may still be open through the overlay: the kernel's orphan list owns it
 * from now on (disk_orphan_collect releases it once no cache or mapping uses it), as for a direct unlink. */
static void adopt(const fat32_file_t* before, fat32_file_t* gone) {
    struct disk_orphan* owner = disk_orphan_prepare(); if (!owner) { r_release(gone); return; }
    gone->native_ino = disk_inode_id(before);
    disk_orphan_adopt(owner, gone);
    memory_file_disk_moved(before, gone);
}
static void pin(struct ovl* o, struct onode* n, const fat32_file_t* real) {   /* the view lost it: keep the real file */
    if (!n->pinned) { n->pinned = kalloc(sizeof(fat32_file_t)); if (!n->pinned) return; }
    *n->pinned = *real; key_unlink(o, n);
}
static void rename_paths(struct ovl* o, const char* from, const char* to) {   /* a directory moved: its descendants too */
    unsigned n = strlen(from);
    for (unsigned h = 0; h < OHASH; h++) for (struct onode* x = o->by_ino[h]; x; x = x->ino_next) {
        if (!x->path || strncmp(x->path, from, n) || x->path[n] != '/') continue;
        unsigned size = strlen(to) + strlen(x->path + n) + 1;
        char* path = size <= FAT32_PATH_MAX ? kalloc(size) : NULL; if (!path) continue;   /* the old path stays, as in set_path */
        strcpy(path, to); strcat(path, x->path + n); drop(x->path); x->path = path;
    }
}
static void ofill(const struct ovl* o, const fat32_file_t* real, const struct onode* n, const char* name, bool merged, fat32_file_t* f) {
    if (f != real) memcpy(f, real, sizeof(*f));   /* (the kernel has no memmove) */
    f->first = n->ino; f->dir_lba = n->path && !n->path[0] ? MOUNT_ROOT_LBA : 1u + n->layer;
    f->dir_off = f->parent = f->entry_index = 0; f->cursor = f->cursor_index = f->linear = f->chain_epoch = 0;
    f->ino = n->ino; f->generation = 0; f->pending = false; f->read_only = false;
    f->mount = o->id; f->native_ino = 0x4000000000000000ULL | ((uint64_t)o->id << 44) | n->ino;   /* as mount.c stamps it: handles handed back keep their mount */
    f->short_name[0] = 0; memset(f->final_short, 0, sizeof(f->final_short)); f->lfn_count = 0;
    if (merged) f->nlink = 1;
    if (name) { strncpy(f->name, name, FAT32_LFN_MAX); f->name[FAT32_LFN_MAX] = 0; }
}

/* ---- lookups: the layer stacks of directories ---- */
static void forget_stacks(struct ovl* o) { for (unsigned i = 0; i < STACKS; i++) { drop(o->stacks[i].path); o->stacks[i].path = NULL; } }
static bool stack_cached(struct ovl* o, const char* rel, uint64_t* mask) {
    for (unsigned i = 0; i < STACKS; i++)
        if (o->stacks[i].path && !strcmp(o->stacks[i].path, rel)) { *mask = o->stacks[i].mask; o->stacks[i].clock = ++o->clock; return true; }
    return false;
}
static void stack_remember(struct ovl* o, const char* rel, uint64_t mask) {
    unsigned pick = 0;
    for (unsigned i = 0; i < STACKS; i++) { if (!o->stacks[i].path) { pick = i; break; } if (o->stacks[i].clock < o->stacks[pick].clock) pick = i; }
    char* copy = dup(rel); if (!copy) return;
    drop(o->stacks[pick].path); o->stacks[pick].path = copy; o->stacks[pick].mask = mask; o->stacks[pick].clock = ++o->clock;
}
static int opaque(struct ovl* o, unsigned i, const char* rel, fat32_file_t* dir) {   /* 1, 0, or -errno: what it hides must not show for want of memory */
    char v[4]; int64_t n = r_xattr(dir, 0, o->opaque_name, v, sizeof(v), 0);
    if (n >= 0) return n == 1 && v[0] == 'y';
    if (n == -12 || n == -5) return (int)n;
    KPATH(p, -12); fat32_file_t marker;   /* no xattrs here: the marker entry */
    if (join(rel, OPQ, p)) return 0;
    int e = r_lookup(&o->layer[i], p, &marker); return !e ? 1 : e == -2 || e == -20 ? 0 : e;
}
/* `rel` below a directory whose stack is `parent`: topmost entry, stack (directories), what lies below. */
static int child(struct ovl* o, uint64_t parent, const char* rel, struct res* r) {
    memset(r, 0, sizeof(*r));
    bool open = true; fat32_file_t* x = kalloc(sizeof(*x)); if (!x) return -12;
    int error = 0;
    for (unsigned i = 0; i < o->count; i++) {
        if (!(parent >> i & 1)) continue;
        int e = r_lookup(&o->layer[i], rel, x);
        if (e == -2 || e == -20) continue;
        if (e) { error = e; break; }
        if (whiteout(x)) { if (!r->found && UPPER(o, i)) r->upper_whiteout = true; break; }
        if (!r->found) {
            r->found = true; r->top = i; r->real = *x; r->lower_top = !UPPER(o, i);
            if (x->is_dir) { r->stack = 1ULL << i; int hides = opaque(o, i, rel, x); if (hides < 0) { error = hides; break; } if (hides) open = false; }
            else open = false;
            continue;
        }
        r->lower_below = true;
        if (open && r->real.is_dir && x->is_dir) { r->stack |= 1ULL << i; int hides = opaque(o, i, rel, x); if (hides < 0) { error = hides; break; } if (hides) open = false; }
        else open = false;
        if (!open) break;
    }
    kfree(x, sizeof(*x));
    return error;
}
static int dir_stack(struct ovl* o, const char* rel, uint64_t* mask) {
    if (!rel[0]) { *mask = all_layers(o); return 0; }
    if (stack_cached(o, rel, mask)) return 0;
    KPATH(prefix, -12); struct res* r = kalloc(sizeof(*r)); if (!r) return -12;
    uint64_t m = all_layers(o); unsigned at = 0; int e = 0;
    for (const char* p = rel; ; ) {
        const char* part = p; while (*p && *p != '/') p++;
        unsigned length = (unsigned)(p - part);
        if (at + length + 2 >= FAT32_PATH_MAX) { e = -36; break; }
        if (at) prefix[at++] = '/';
        memcpy(prefix + at, part, length); at += length; prefix[at] = 0;
        if ((e = child(o, m, prefix, r))) break;
        if (!r->found) { e = -2; break; }
        if (!r->real.is_dir) { e = -20; break; }
        m = r->stack; stack_remember(o, prefix, m);
        if (!*p) break;
        p++;
    }
    kfree(r, sizeof(*r));
    if (!e) *mask = m;
    return e;
}
static int resolve(struct ovl* o, const char* rel, struct res* r) {
    if (!rel[0]) {
        memset(r, 0, sizeof(*r)); r->found = true; r->top = 0; r->stack = all_layers(o); r->lower_top = !o->upper;
        return r_lookup(&o->layer[0], "", &r->real);
    }
    if (!strcmp(leaf_of(rel), OPQ)) { memset(r, 0, sizeof(*r)); return 0; }   /* the marker is never visible */
    KPATH(parent, -12); parent_of(rel, parent);
    uint64_t stack; int e = dir_stack(o, parent, &stack); if (e) return e;
    return child(o, stack, rel, r);
}
static int real_of(struct ovl* o, const fat32_file_t* f, fat32_file_t* real, struct onode** out) {
    struct onode* n = by_ino(o, f->first); if (!n) return -116;
    if (out) *out = n;
    if (n->pinned) { *real = *n->pinned; return 0; }
    int e = r_lookup(&o->layer[n->layer], n->path, real);
    if (e) return e == -2 || e == -20 ? -116 : e;
    return real_id(real) == n->key ? 0 : -116;   /* something else has that path now (ESTALE) */
}

/* ---- names below a merged directory ---- */
struct seen { struct seen* next; unsigned length; bool hidden; char name[]; };
struct seen_set { struct seen* table[256]; };
static unsigned name_hash(const char* s) { unsigned h = 2166136261u; while (*s) h = (h ^ (uint8_t)*s++) * 16777619u; return h & 255; }
static struct seen* seen_find(struct seen_set* set, const char* name) {
    for (struct seen* s = set->table[name_hash(name)]; s; s = s->next) if (!strcmp(s->name, name)) return s;
    return NULL;
}
static int seen_add(struct seen_set* set, const char* name, bool hidden) {
    unsigned n = strlen(name), h = name_hash(name);
    struct seen* s = kalloc(sizeof(*s) + n + 1); if (!s) return -12;
    s->length = n; s->hidden = hidden; memcpy(s->name, name, n + 1); s->next = set->table[h]; set->table[h] = s;
    return 0;
}
static void seen_free(struct seen_set* set) {
    for (unsigned i = 0; i < 256; i++) while (set->table[i]) { struct seen* s = set->table[i]; set->table[i] = s->next; kfree(s, sizeof(*s) + s->length + 1); }
}
static bool dot(const char* name) { return !strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, OPQ); }
/* Every visible name of the merged directory `rel` (stack): emit(context, layer, entry, name) per name; returns 0, an
 * error, or what emit returned when it stopped (non-zero). */
static int merged_names(struct ovl* o, const char* rel, uint64_t stack, int (*emit)(struct ovl*, void*, unsigned, fat32_file_t*), void* context) {
    struct seen_set* set = kalloc(sizeof(*set)); if (!set) return -12;
    memset(set, 0, sizeof(*set));
    fat32_file_t* dir = kalloc(sizeof(*dir)), *x = kalloc(sizeof(*x));
    int result = dir && x ? 0 : -12;
    for (unsigned i = 0; i < o->count && !result; i++) {
        if (!(stack >> i & 1)) continue;
        if ((result = r_lookup(&o->layer[i], rel, dir))) { if (result == -2) result = 0; continue; }
        if (!dir->is_dir) continue;
        uint64_t cookie = 0;
        for (;;) {
            int r = r_readdir(dir, &cookie, x);
            if (r < 0) { result = -5; break; }
            if (!r) break;
            if (dot(x->name) || seen_find(set, x->name)) continue;
            bool hidden = whiteout(x);
            if ((result = seen_add(set, x->name, hidden))) break;
            if (!hidden && (result = emit(o, context, i, x))) break;
        }
    }
    if (dir) kfree(dir, sizeof(*dir));
    if (x) kfree(x, sizeof(*x));
    seen_free(set); kfree(set, sizeof(*set));
    return result;
}
static int emit_any(struct ovl* o, void* context, unsigned layer, fat32_file_t* x) { (void)o; (void)context; (void)layer; (void)x; return -39; }
static int merged_empty(struct ovl* o, const char* rel, uint64_t stack) { return merged_names(o, rel, stack, emit_any, NULL); }
/* Remove the whiteouts and the marker inside the upper directory rel (an rmdir of a merged-empty directory). */
static int clean_upper(struct ovl* o, const char* rel) {
    fat32_file_t* dir = kalloc(sizeof(*dir)), *x = kalloc(sizeof(*x)); int e = dir && x ? 0 : -12;
    if (!e) e = r_lookup(&o->layer[0], rel, dir);
    for (unsigned rounds = 0; !e && rounds < 100000; rounds++) {
        uint64_t cookie = 0; bool removed = false;
        for (;;) {
            int r = r_readdir(dir, &cookie, x);
            if (r < 0) { e = -5; break; }
            if (!r) break;
            if (!strcmp(x->name, ".") || !strcmp(x->name, "..")) continue;
            if (!whiteout(x) && strcmp(x->name, OPQ)) { e = -39; break; }
            KPATH_TRY(p); if ((e = p ? join(rel, x->name, p) : -12)) break;
            removed = !(e = r_remove(&o->layer[0], p, 0));
            break;   /* listing again from the start: cookies of a changed directory may move */
        }
        if (!removed) break;
    }
    if (dir) kfree(dir, sizeof(*dir));
    if (x) kfree(x, sizeof(*x));
    return e;
}

/* ---- copy-up ---- */
static bool may_copy_xattr(const struct ovl* o, const char* name) { return !private_name(o, name); }
static void copy_xattrs(struct ovl* o, fat32_file_t* from, fat32_file_t* to) {
    int64_t size = r_xattr(from, 2, NULL, NULL, 0, 1);
    if (size <= 0 || size > 65536) return;
    char* list = (void*)arena_alloc((uint64_t)size); if (!list) return;
    void* value = (void*)page_alloc();
    if (value && r_xattr(from, 2, NULL, list, (uint64_t)size, 1) == size)
        for (int64_t at = 0; at < size; at += (int64_t)strlen(list + at) + 1) {
            const char* name = list + at; if (!name[0] || !may_copy_xattr(o, name)) continue;
            int64_t n = r_xattr(from, 0, name, value, 4096, 0);
            if (n >= 0) { r_xattr(to, 1, name, value, (uint64_t)n, 0); continue; }
            int64_t need = n == -34 ? r_xattr(from, 0, name, NULL, 0, 0) : -1;   /* a big value (up to 64 KiB) */
            void* big = need > 0 && need <= 65536 ? (void*)arena_alloc((uint64_t)need) : NULL;
            if (big && r_xattr(from, 0, name, big, (uint64_t)need, 0) == need) r_xattr(to, 1, name, big, (uint64_t)need, 0);
            if (big) arena_free((uint64_t)big, (uint64_t)need);
        }
    if (value) arena_free((uint64_t)value, 4096);
    arena_free((uint64_t)list, (uint64_t)size);
}
static int set_opaque(struct ovl* o, const char* rel, fat32_file_t* dir) {
    int64_t e = r_xattr(dir, 1, o->opaque_name, "y", 1, 0);
    if (e != -95 && e != -28) return (int)e;   /* no room or no xattrs there: the marker entry */
    KPATH(p, -12); fat32_file_t marker; int j = join(rel, OPQ, p); if (j) return j;
    e = r_create(&o->layer[0], p, S_IFREG, o->uid, o->gid, 0, NULL, &marker);
    return e == -17 ? 0 : (int)e;
}
static int whiteout_at(struct ovl* o, const char* rel) {
    fat32_file_t w; return r_create(&o->layer[0], rel, S_IFCHR, o->uid, o->gid, 0, NULL, &w);
}
static void temp_name(struct ovl* o, char* out) {
    static const char hex[] = "0123456789abcdef"; uint32_t n = ++o->temp;
    strcpy(out, "#ovl"); unsigned at = 4;
    for (int shift = 28; shift >= 0; shift -= 4) out[at++] = hex[(n >> shift) & 15];
    out[at] = 0;
}
static void set_times(fat32_file_t* real, const fat32_file_t* like) {
    struct mount_attr a = {.valid = EXT4_ATTR_ATIME | EXT4_ATTR_MTIME, .atime = like->atime, .mtime = like->mtime};
    r_setattr(real, &a);
}
/* Build `source` (the topmost lower object at rel) in workdir/work, then rename it to rel in the upper. */
static int copy_object(struct ovl* o, const char* rel, fat32_file_t* source, bool data) {
    char temp[24]; temp_name(o, temp);
    fat32_file_t* made = kalloc(sizeof(*made)), *moved = kalloc(sizeof(*moved)), *replaced = kalloc(sizeof(*replaced));
    int e = made && moved && replaced ? r_settle(source) : -12;
    uint32_t type = source->mode & S_IFMT, mode = source->mode & 07777;
    if (!e) {
        if (type == S_IFLNK) {
            char* target = kalloc(4096);
            if (!target) e = -12;
            else {
                int64_t n = r_read(source, 0, 4095, target);
                if (n <= 0) e = n < 0 ? (int)n : -5;
                else { target[n] = 0; e = r_create(&o->work, temp, S_IFLNK | 0777, source->uid, source->gid, 0, target, made); }
                kfree(target, 4096);
            }
        } else e = r_create(&o->work, temp, type | mode, source->uid, source->gid, type == S_IFCHR || type == S_IFBLK ? source->rdev : 0, NULL, made);
    }
    if (!e && type == S_IFREG && data && source->size) {
        uint8_t* buffer = (void*)arena_alloc(65536);
        if (!buffer) e = -12;
        for (uint64_t at = 0; !e && at < source->size; ) {
            uint64_t want = source->size - at < 65536 ? source->size - at : 65536;
            int64_t n = r_read(source, at, want, buffer);
            if (n < 0) { e = (int)n; break; }
            if (!n) break;
            int64_t w = r_write(made, at, (uint64_t)n, buffer);
            if (w != n) { e = w < 0 ? (int)w : -28; break; }
            at += (uint64_t)n;
        }
        if (buffer) arena_free((uint64_t)buffer, 65536);
    }
    if (!e) {
        copy_xattrs(o, source, made);
        if (type != S_IFLNK) {   /* the creation applied no umask, but keep set-ID bits exactly */
            struct mount_attr a = {.valid = EXT4_ATTR_MODE, .mode = mode}; r_setattr(made, &a);
        }
        set_times(made, source);
        e = r_rename(&o->work, temp, &o->layer[0], rel, 1, moved, replaced);
    }
    if (e && made && (made->ino || made->first)) r_remove(&o->work, temp, type == S_IFDIR ? 1 : 0);
    if (made) kfree(made, sizeof(*made));
    if (moved) kfree(moved, sizeof(*moved));
    if (replaced) kfree(replaced, sizeof(*replaced));
    return e;
}
/* rel (a visible object) gets an upper entry: its parents first, then itself (rekeyed: same st_ino). */
static int copy_up(struct ovl* o, const char* rel, bool data) {
    if (!o->upper) return -30;
    KPATH(prefix, -12); struct res* r = kalloc(sizeof(*r)); if (!r) return -12;
    unsigned at = 0; int e = 0;
    for (const char* p = rel; ; ) {   /* rel's components from the top: each one in the upper */
        const char* part = p; while (*p && *p != '/') p++;
        unsigned length = (unsigned)(p - part);
        if (at + length + 2 >= FAT32_PATH_MAX) { e = -36; break; }
        if (at) prefix[at++] = '/';
        memcpy(prefix + at, part, length); at += length; prefix[at] = 0;
        if ((e = resolve(o, prefix, r))) break;
        if (!r->found) { e = -2; break; }
        bool last = !*p;
        if (!last && !r->real.is_dir) { e = -20; break; }
        if (!UPPER(o, r->top)) {
            struct onode* n = onode_for(o, r->top, &r->real, prefix);
            if ((e = copy_object(o, prefix, &r->real, data || !last))) break;
            forget_stacks(o);
            fat32_file_t* up = kalloc(sizeof(*up));
            if (!up) { e = -12; break; }
            if (!(e = r_lookup(&o->layer[0], prefix, up)) && n) key_link(o, n, 0, real_id(up));
            kfree(up, sizeof(*up));
            if (e) break;
        }
        if (last) break;
        p++;
    }
    kfree(r, sizeof(*r));
    return e;
}
static int make_parents(struct ovl* o, const char* rel) {
    KPATH(parent, -12); parent_of(rel, parent);
    return parent[0] ? copy_up(o, parent, false) : 0;
}
static int ensure_upper(struct ovl* o, fat32_file_t* f, fat32_file_t* real, struct onode** out, bool data) {
    struct onode* n; int e = real_of(o, f, real, &n); if (e) return e;
    if (out) *out = n;
    if (n->pinned) return UPPER(o, n->layer) ? 0 : -30;   /* removed from the view: an upper file stays writable, a lower one not */
    if (UPPER(o, n->layer)) return 0;
    if ((e = copy_up(o, n->path, data))) return e;
    return real_of(o, f, real, NULL);
}

/* ---- mount ---- */
static int layer_open(struct ovl* o, const char* given, struct layer* l, bool upper) {
    if (!given[0]) return -22;
    if (strlen(given) >= FAT32_PATH_MAX) return -36;
    KPATH(path, -12); strcpy(path, given); struct open_file* bound = NULL;
    int e = kernel_path_at((uint64_t)-100, path, true, &bound); if (e) return e;
    if (bound) { const char* p = fd_internal_path(bound); if (!p || p[0] != '/') return -22; strcpy(path, p); }
    struct mount* fs = NULL; KPATH(rest, -12);
    if ((e = mount_resolve_layer(path, &fs, rest))) return e;
    if (fs && fs->ops == &overlay_mount_ops) return -22;   /* no stacking */
    if (!fs) { unsigned n = strlen(rest); while (n && rest[n - 1] == '/') rest[--n] = 0; }
    if (upper && (fs ? !(fs->ops->flags & MOUNT_POSIX) || !fs->ops->create || !fs->ops->rename || !fs->ops->unlink : !disk_posix())) return -22;
    l->fs = fs; l->base = dup(rest); if (!l->base) return -12;
    fat32_file_t d; e = r_lookup(l, "", &d);
    if (!e && !d.is_dir) e = -20;
    if (e) { drop(l->base); l->base = NULL; return e; }
    if (fs) mount_layer_get(fs);
    (void)o; return 0;
}
static bool overlapping(const struct layer* a, const struct layer* b) {   /* one directory inside (or equal to) the other */
    if (!a->base || !b->base || a->fs != b->fs) return false;
    unsigned x = strlen(a->base), y = strlen(b->base), n = x < y ? x : y;
    const char *shorter = x < y ? a->base : b->base, *longer = x < y ? b->base : a->base;
    return !strncmp(shorter, longer, n) && (!n || longer[n] == '/' || !longer[n]);
}
static void layer_close(struct layer* l) {
    if (!l->base) return;
    if (l->fs) mount_layer_put(l->fs);
    drop(l->base); l->base = NULL; l->fs = NULL;
}
static void ovl_free(struct ovl* o) {
    for (unsigned h = 0; h < OHASH; h++) while (o->by_ino[h]) onode_free(o, o->by_ino[h]);
    for (unsigned i = 0; i < SNAPS; i++) if (o->snaps[i].data) arena_free((uint64_t)o->snaps[i].data, o->snaps[i].capacity);
    forget_stacks(o);
    for (unsigned i = 0; i < o->count; i++) layer_close(&o->layer[i]);
    layer_close(&o->work);
    kfree(o, sizeof(*o));
}
/* one option: up to an unescaped ',' (escapes stay for the lowerdir split) */
static char* next_option(char** cursor) {
    char* start = *cursor, *p = start;
    while (*p && *p != ',') { if (*p == '\\' && p[1]) p++; p++; }
    if (*p) *p++ = 0;
    *cursor = p; return start;
}
static void unescape(char* s) {
    char* out = s;
    for (char* p = s; *p; p++) { if (*p == '\\' && p[1]) p++; *out++ = *p; }
    *out = 0;
}
static int add_lower(struct ovl* o, char* path, unsigned* lowers, struct layer* lower) {
    if (*lowers >= LAYERS) return -22;
    unescape(path);
    struct layer* l = &lower[(*lowers)++];
    int e = layer_open(o, path, l, false); if (e) { (*lowers)--; return e; }
    return 0;
}
static int o_mount(struct mount* m, char* options) {
    struct ovl* o = kalloc(sizeof(*o)); if (!o) return -12;
    memset(o, 0, sizeof(*o)); o->next_ino = 1;
    strncpy(m->options, options, sizeof(m->options) - 1); m->options[sizeof(m->options) - 1] = 0;   /* as given (mountinfo) */
    struct layer* lower = kalloc(sizeof(struct layer) * LAYERS); if (!lower) { kfree(o, sizeof(*o)); return -12; }
    memset(lower, 0, sizeof(struct layer) * LAYERS);
    unsigned lowers = 0; char *upperdir = NULL, *workdir = NULL; int e = 0;
    for (char* cursor = options; *cursor && !e; ) {
        char* option = next_option(&cursor); if (!option[0]) continue;
        char* value = option; while (*value && *value != '=') { if (*value == '\\' && value[1]) value++; value++; }
        if (*value) *value++ = 0; else value = NULL;
        if (!strcmp(option, "lowerdir")) {
            if (!value || !value[0]) { e = -22; break; }
            if (lowers) { e = -22; break; }   /* lowerdir= once, before any lowerdir+ */
            for (char* p = value; *p && !e; ) {
                char* start = p;
                while (*p && *p != ':') { if (*p == '\\' && p[1]) p++; p++; }
                char end = *p; *p = 0;
                e = add_lower(o, start, &lowers, lower);
                p = end ? p + 1 : p;
                if (end && !*p) e = -22;
            }
        } else if (!strcmp(option, "lowerdir+")) { if (!value || !value[0]) e = -22; else e = add_lower(o, value, &lowers, lower); }
        else if (!strcmp(option, "upperdir")) { if (!value || upperdir) e = -22; else { unescape(value); upperdir = value; } }
        else if (!strcmp(option, "workdir")) { if (!value || workdir) e = -22; else { unescape(value); workdir = value; } }
        else if (!strcmp(option, "userxattr") && !value) o->userxattr = true;
        else if (!strcmp(option, "volatile") && !value) o->volatile_mode = true;
        else if (!strcmp(option, "default_permissions") && !value) {}
        else if (!strcmp(option, "redirect_dir") && value && (!strcmp(value, "off") || !strcmp(value, "nofollow") || !strcmp(value, "follow") || !strcmp(value, "on"))) {}
        else if ((!strcmp(option, "index") || !strcmp(option, "metacopy") || !strcmp(option, "nfs_export")) && value && !strcmp(value, "off")) {}
        else if (!strcmp(option, "xino") && value && (!strcmp(value, "off") || !strcmp(value, "auto") || !strcmp(value, "on"))) {}
        else if (!strcmp(option, "uuid") && value && (!strcmp(value, "null") || !strcmp(value, "off") || !strcmp(value, "on") || !strcmp(value, "auto"))) {}
        else if ((!strcmp(option, "ro") || !strcmp(option, "rw")) && !value) {}
        else e = -22;
    }
    if (!e && !lowers) e = -22;                               /* missing 'lowerdir' */
    if (!e && upperdir && !workdir) e = -22;                  /* missing 'workdir' */
    if (!e && !upperdir && lowers < 2) e = -22;               /* at least 2 lowerdir are needed while upperdir nonexistent */
    if (!e && upperdir) { if ((e = layer_open(o, upperdir, &o->layer[0], true)) == 0) { o->upper = true; o->count = 1; } }
    if (!e && upperdir && (e = layer_open(o, workdir, &o->work, true)) == 0) {
        struct layer* u = &o->layer[0];
        if (o->work.fs != u->fs) e = -22;                     /* workdir and upperdir must reside under the same mount */
        else {
            unsigned a = strlen(u->base), b = strlen(o->work.base);
            const char *shorter = a < b ? u->base : o->work.base, *longer = a < b ? o->work.base : u->base;
            unsigned n = a < b ? a : b;
            if (!strncmp(shorter, longer, n) && (longer[n] == '/' || !longer[n] || !n)) e = -22;   /* one inside the other */
        }
        if (!e) {   /* workdir/work: copy-ups are built there */
            fat32_file_t d; int found = r_lookup(&o->work, "work", &d);
            if (found == -2) found = r_create(&o->work, "work", S_IFDIR, mount_current_uid(), mount_current_gid(), 0, NULL, &d);
            else if (!found && !d.is_dir) found = -20;
            if (found) e = found;
            else {
                unsigned size = strlen(o->work.base) + 6; char* base = size < FAT32_PATH_MAX ? kalloc(size) : NULL;
                if (!base) e = size < FAT32_PATH_MAX ? -12 : -36;
                else { strcpy(base, o->work.base); strcat(base, "/work"); drop(o->work.base); o->work.base = base; }
            }
        }
    }
    if (!e && o->count + lowers > LAYERS) e = -22;
    for (unsigned i = 0; i < lowers; i++) {
        if (!e) o->layer[o->count++] = lower[i];
        else layer_close(&lower[i]);
    }
    kfree(lower, sizeof(struct layer) * LAYERS);
    for (unsigned i = 0; !e && i < o->count; i++) {   /* overlapping layers: ELOOP (Linux ovl_check_layer) */
        for (unsigned j = i + 1; !e && j < o->count; j++) if (overlapping(&o->layer[i], &o->layer[j])) e = -40;
        if (!e && o->upper && i && overlapping(&o->work, &o->layer[i])) e = -40;
    }
    if (e) { ovl_free(o); return e; }
    if (!o->upper) m->flags |= MS_RDONLY;
    strcpy(o->opaque_name, o->userxattr ? "user.overlay.opaque" : "trusted.overlay.opaque");
    o->uid = mount_current_uid(); o->gid = mount_current_gid(); o->id = m->id;
    fat32_file_t root; if ((e = r_lookup(&o->layer[0], "", &root)) || !onode_for(o, 0, &root, "")) { ovl_free(o); return e ? e : -12; }
    m->sb = o;
    return 0;
}
static int o_unmount(struct mount* m, bool force) { (void)force; if (m->sb) ovl_free(m->sb); m->sb = NULL; return 0; }
static int o_sync(struct mount* m) {
    struct ovl* o = m->sb; if (!o || !o->upper || o->volatile_mode) return 0;
    struct mount* fs = o->layer[0].fs;
    if (!fs) return ext4_sync();
    return fs->ops->sync && !fs->dead ? fs->ops->sync(fs) : 0;
}
static int o_statfs(struct mount* m, struct mount_statfs* s) {
    struct ovl* o = m->sb; struct mount* fs = o->layer[0].fs; int e = 0;
    if (fs) e = fs->dead ? -5 : fs->ops->statfs ? fs->ops->statfs(fs, s) : 0;
    else if (disk_posix()) {
        struct ext4_volume v; if (!(e = ext4_statfs(&v))) { s->block_size = v.block_size; s->blocks = v.blocks; s->free = s->available = v.free_blocks; s->files = v.files; s->free_files = v.free_files; }
    }
    s->type = OVL_MAGIC; s->name_max = 255;
    return e;
}
static int o_remount(struct mount* m, uint64_t flags, char* options) { (void)m; (void)flags; (void)options; return 0; }

/* ---- lookups and data ---- */
static int o_lookup(struct mount* m, const char* path, fat32_file_t* out) {
    struct ovl* o = m->sb; struct res* r = kalloc(sizeof(*r)); if (!r) return -12;
    int e = resolve(o, path, r);
    if (!e && !r->found) e = -2;
    if (!e) {
        struct onode* n = onode_for(o, r->top, &r->real, path);
        if (!n) e = -12;
        else ofill(o, &r->real, n, path[0] ? leaf_of(path) : NULL, r->real.is_dir && __builtin_popcountll(r->stack) > 1, out);
    }
    kfree(r, sizeof(*r)); return e;
}
static int o_refresh(struct mount* m, fat32_file_t* f) {
    struct ovl* o = m->sb; fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    struct onode* n; int e = real_of(o, f, real, &n);
    if (!e) e = r_refresh(real);
    if (!e) { char name[FAT32_LFN_MAX + 1]; strcpy(name, f->name); ofill(o, real, n, name, f->is_dir && f->nlink == 1 && real->nlink != 1, f); }
    kfree(real, sizeof(*real)); return e;
}
static int64_t o_read(struct mount* m, fat32_file_t* f, uint64_t offset, uint64_t length, void* buffer) {
    struct ovl* o = m->sb; fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    int64_t e = real_of(o, f, real, NULL);
    if (!e) e = real->is_dir ? -21 : r_read(real, offset, length, buffer);
    kfree(real, sizeof(*real)); return e;
}
static int64_t o_write(struct mount* m, fat32_file_t* f, uint64_t offset, uint64_t length, const void* buffer) {
    struct ovl* o = m->sb; fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    struct onode* n; int64_t e = ensure_upper(o, f, real, &n, true);
    if (!e) { e = r_write(real, offset, length, buffer); if (e >= 0) ofill(o, real, n, f->name, false, f); }
    kfree(real, sizeof(*real)); return e;
}
static int o_truncate(struct mount* m, fat32_file_t* f, uint64_t size) {
    struct ovl* o = m->sb; fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    struct onode* n; int e = ensure_upper(o, f, real, &n, size != 0);
    if (!e) { e = r_truncate(real, size); if (!e) ofill(o, real, n, f->name, false, f); }
    kfree(real, sizeof(*real)); return e;
}
static int o_setattr(struct mount* m, fat32_file_t* f, const struct mount_attr* a) {
    struct ovl* o = m->sb; fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    struct onode* n; int e = ensure_upper(o, f, real, &n, !(a->valid & MOUNT_ATTR_SIZE) || a->size);
    if (!e) { e = r_setattr(real, a); if (!e) { char name[FAT32_LFN_MAX + 1]; strcpy(name, f->name); ofill(o, real, n, name, false, f); } }
    kfree(real, sizeof(*real)); return e;
}
static int o_fsync(struct mount* m, fat32_file_t* f) {
    struct ovl* o = m->sb; if (o->volatile_mode) return 0;
    fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    int e = real_of(o, f, real, NULL);
    if (!e) {
        if (!real->mount) e = disk_posix() ? ext4_sync() : 0;
        else { struct mount* fs = fs_of(real); e = !fs || fs->dead ? -5 : fs->ops->fsync ? fs->ops->fsync(fs, real) : 0; }
    }
    kfree(real, sizeof(*real)); return e;
}
static int o_fallocate(struct mount* m, fat32_file_t* f, unsigned mode, uint64_t offset, uint64_t length) {
    struct ovl* o = m->sb; fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    struct onode* n; int e = ensure_upper(o, f, real, &n, true);
    if (!e) {
        if (!real->mount) e = ext4_fallocate(real, mode, offset, length);
        else { struct mount* fs = fs_of(real); e = !fs || fs->dead ? -5 : fs->ops->fallocate ? fs->ops->fallocate(fs, real, mode, offset, length) : -95; if (fs) mount_stamp(fs, real); }
        if (!e) { r_refresh(real); ofill(o, real, n, f->name, false, f); }
    }
    kfree(real, sizeof(*real)); return e;
}
static struct memory_file* o_cache(struct mount* m, const fat32_file_t* f, bool create) {
    struct ovl* o = m->sb; if (!o || (f->mode & S_IFMT) != S_IFREG) return NULL;
    fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return NULL;
    struct memory_file* cache = NULL;
    if (!real_of(o, f, real, NULL) && (real->mode & S_IFMT) == S_IFREG) cache = create ? memory_file_disk_cache(real) : memory_file_disk_find(real);
    kfree(real, sizeof(*real)); return cache;
}
/* open for writing or with O_TRUNC (mount.c mount_open_write): the copy-up, before the page cache is chosen */
static int o_open(struct mount* m, const char* path, fat32_file_t* f, uint64_t flags) {
    struct ovl* o = m->sb; if (!(flags & (3 | 0x200)) || f->is_dir) return 0;
    struct onode* n = by_ino(o, f->first);
    if (n && n->pinned) return 0;
    if (n && UPPER(o, n->layer)) return 0;
    int e = copy_up(o, path, !(flags & 0x200)); if (e) return e;
    return o_lookup(m, path, f);
}

/* ---- readdir: per-listing snapshots ---- */
struct record { uint32_t ino, mode, uid, gid; uint64_t size; int64_t mtime; uint16_t length; char name[]; };
struct build { struct snap* s; const char* rel; int error; };
static int emit_record(struct ovl* o, void* context, unsigned layer, fat32_file_t* x) {
    struct build* b = context; struct snap* s = b->s;
    KPATH(path, -12); int e = join(b->rel, x->name, path); if (e) return e;
    struct onode* n = onode_for(o, layer, x, path); if (!n) return -12;
    unsigned length = strlen(x->name), size = (unsigned)((sizeof(struct record) + length + 1 + 7) & ~7ULL);
    if (s->bytes + size > s->capacity) {
        uint32_t capacity = s->capacity ? s->capacity * 2 : 8192; while (capacity < s->bytes + size) capacity *= 2;
        uint8_t* data = (void*)arena_alloc(capacity); if (!data) return -12;
        if (s->data) { memcpy(data, s->data, s->bytes); arena_free((uint64_t)s->data, s->capacity); }
        s->data = data; s->capacity = capacity;
    }
    struct record* r = (void*)(s->data + s->bytes);
    r->ino = n->ino; r->mode = x->mode; r->uid = x->uid; r->gid = x->gid; r->size = x->size; r->mtime = x->mtime; r->length = (uint16_t)length;
    memcpy(r->name, x->name, length + 1);
    s->bytes += size; s->count++;
    return s->count >= 0xFFFFF ? -27 : 0;
}
static struct snap* snap_build(struct ovl* o, struct onode* dir, int* error) {
    KPATH_TRY(rel); if (!rel) { *error = -12; return NULL; }
    unsigned pick = 0;
    for (unsigned i = 0; i < SNAPS; i++) { if (!o->snaps[i].gen) { pick = i; break; } if (o->snaps[i].clock < o->snaps[pick].clock) pick = i; }
    struct snap* s = &o->snaps[pick];
    s->bytes = s->count = s->cursor_index = s->cursor_offset = 0; s->dir = dir->ino;
    o->snap_gen = o->snap_gen % 4095 + 1; s->gen = o->snap_gen; s->clock = ++o->clock;
    uint64_t stack; int e = dir_stack(o, dir->path, &stack);
    strcpy(rel, dir->path);
    struct build b = {s, rel, 0};
    if (!e) e = merged_names(o, rel, stack, emit_record, &b);
    if (e) { s->gen = 0; *error = e; return NULL; }
    return s;
}
static int o_readdir(struct mount* m, const fat32_file_t* dir, uint64_t* cookie, fat32_file_t* out) {
    struct ovl* o = m->sb; struct onode* n = by_ino(o, dir->first); if (!n || n->pinned) return n ? 0 : -116;
    uint32_t gen = (uint32_t)(*cookie >> 20) & 0xFFF, index = (uint32_t)(*cookie & 0xFFFFF);
    struct snap* s = NULL;
    if (*cookie) for (unsigned i = 0; i < SNAPS; i++) if (o->snaps[i].gen == gen && o->snaps[i].dir == n->ino) s = &o->snaps[i];
    if (!s) { int e = 0; s = snap_build(o, n, &e); if (!s) return e; }
    s->clock = ++o->clock;
    if (index >= s->count) return 0;
    uint32_t at = 0, offset = 0;
    if (index >= s->cursor_index) { at = s->cursor_index; offset = s->cursor_offset; }
    while (at < index) { struct record* r = (void*)(s->data + offset); offset += (uint32_t)((sizeof(struct record) + r->length + 1 + 7) & ~7ULL); at++; }
    struct record* r = (void*)(s->data + offset);
    memset(out, 0, sizeof(*out));
    out->first = r->ino; out->dir_lba = 1; out->ino = r->ino; out->mode = r->mode; out->uid = r->uid; out->gid = r->gid;
    out->is_dir = (r->mode & S_IFMT) == S_IFDIR; out->size = out->is_dir ? 0 : r->size; out->mtime = r->mtime; out->nlink = 1;
    strncpy(out->name, r->name, FAT32_LFN_MAX); out->name[FAT32_LFN_MAX] = 0;
    s->cursor_index = index + 1; s->cursor_offset = offset + (uint32_t)((sizeof(struct record) + r->length + 1 + 7) & ~7ULL);
    *cookie = (uint64_t)s->gen << 20 | (index + 1);
    return 1;
}

/* ---- namespace changes ---- */
static int o_create(struct mount* m, const char* path, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t rdev, const char* target, fat32_file_t* out) {
    struct ovl* o = m->sb; if (!o->upper) return -30;
    if (!strcmp(leaf_of(path), OPQ)) return -22;   /* the opaque marker's name is reserved here */
    struct res* r = kalloc(sizeof(*r)); if (!r) return -12;
    fat32_file_t* made = kalloc(sizeof(*made)); if (!made) { kfree(r, sizeof(*r)); return -12; }
    int e = resolve(o, path, r);
    if (!e && r->found) e = -17;
    if (!e) e = make_parents(o, path);
    if (!e && r->upper_whiteout) { e = r_remove(&o->layer[0], path, 0); forget_stacks(o); }
    if (!e && (e = r_create(&o->layer[0], path, mode, uid, gid, rdev, target, made)) && r->upper_whiteout) whiteout_at(o, path);   /* what it hid stays hidden */
    if (!e && (mode & S_IFMT) == S_IFDIR) {
        if (r->upper_whiteout) set_opaque(o, path, made);   /* it replaces a removed lower entry: nothing below shows through */
        forget_stacks(o);
    }
    if (!e) {
        struct onode* n = onode_for(o, 0, made, path);
        if (!n) e = -12; else ofill(o, made, n, leaf_of(path), false, out);
    }
    kfree(made, sizeof(*made)); kfree(r, sizeof(*r)); return e;
}
static int o_unlink(struct mount* m, const char* path, int directory, fat32_file_t* victim) {
    struct ovl* o = m->sb; if (!o->upper) return -30;
    if (!path[0]) return -16;
    struct res* r = kalloc(sizeof(*r)); if (!r) return -12;
    fat32_file_t* gone = kalloc(sizeof(*gone)); if (!gone) { kfree(r, sizeof(*r)); return -12; }
    int e = resolve(o, path, r);
    if (!e && !r->found) e = -2;
    bool dir = !e && r->real.is_dir;
    if (!e && directory == 1 && !dir) e = -20;
    if (!e && directory == 0 && dir) e = -21;
    if (!e && dir) e = merged_empty(o, path, r->stack);
    bool need_whiteout = r->lower_top || r->lower_below;
    if (!e && need_whiteout) e = make_parents(o, path);
    struct onode* n = NULL;
    if (!e) { n = onode_for(o, r->top, &r->real, path); if (!n) e = -12; }
    if (!e) {
        ofill(o, &r->real, n, leaf_of(path), false, victim);
        if (UPPER(o, r->top)) {
            if (dir) e = clean_upper(o, path);
            if (!e) e = r_unlink(&o->layer[0], path, dir ? 1 : 0, gone);
            if (!e) {
                if (gone->detached) { adopt(&r->real, gone); pin(o, n, gone); victim->detached = true; victim->nlink = 0; }
                else { victim->nlink = gone->nlink; victim->detached = false; }
            }
        } else { pin(o, n, &r->real); victim->detached = true; victim->nlink = 0; }
    }
    if (!e && need_whiteout) e = whiteout_at(o, path);
    if (!e) forget_stacks(o);
    kfree(gone, sizeof(*gone)); kfree(r, sizeof(*r)); return e;
}
static int o_release(struct mount* m, fat32_file_t* f) {
    struct ovl* o = m->sb; if (!o) return 0;
    struct onode* n = by_ino(o, f->first);
    if (n && n->pinned && n->path && n->path[0]) onode_free(o, n);
    return 0;
}
static bool upper_only_dir(const struct res* r, const struct ovl* o) { return UPPER(o, r->top) && !r->lower_below && __builtin_popcountll(r->stack) == 1; }
static int o_rename(struct mount* m, const char* from, const char* to, unsigned flags, fat32_file_t* moved, fat32_file_t* replaced) {
    struct ovl* o = m->sb; if (!o->upper) return -30;
    if (flags & ~3u) return -22;
    if (!from[0] || !to[0]) return -16;
    if (!strcmp(leaf_of(to), OPQ)) return -22;
    struct res *a = kalloc(sizeof(*a)), *b = kalloc(sizeof(*b));
    fat32_file_t *before = kalloc(sizeof(*before)), *rm = kalloc(sizeof(*rm)), *rr = kalloc(sizeof(*rr)), *tb = kalloc(sizeof(*tb));
    int e = a && b && before && rm && rr && tb ? 0 : -12;
    memset(replaced, 0, sizeof(*replaced));
    if (!e) e = resolve(o, from, a);
    if (!e && !a->found) e = -2;
    if (!e) e = resolve(o, to, b);
    bool exchange = flags & 2, adir = !e && a->real.is_dir, bdir = !e && b->found && b->real.is_dir;
    struct onode *na = NULL, *nb = NULL;
    if (!e && b->found && a->top == b->top && real_id(&a->real) == real_id(&b->real)) {   /* the same object */
        na = onode_for(o, a->top, &a->real, from);
        if (!na) e = -12; else ofill(o, &a->real, na, leaf_of(to), false, moved);
        goto done;
    }
    if (!e && (flags & 1) && b->found) e = -17;
    if (!e && exchange && !b->found) e = -2;
    if (!e && adir) { unsigned n = strlen(from); if (!strncmp(to, from, n) && to[n] == '/') e = -22; }   /* into itself */
    if (!e && exchange && bdir) { unsigned n = strlen(to); if (!strncmp(from, to, n) && from[n] == '/') e = -22; }
    if (!e && adir && !upper_only_dir(a, o)) e = -18;   /* EXDEV: merged or lower directories stay where they are */
    if (!e && exchange && bdir && !upper_only_dir(b, o)) e = -18;
    if (!e && !exchange && b->found) {
        if (adir && !bdir) e = -20;
        else if (!adir && bdir) e = -21;
        else if (bdir) e = merged_empty(o, to, b->stack);
    }
    if (!e) { na = onode_for(o, a->top, &a->real, from); if (!na) e = -12; }
    if (!e && b->found) { nb = onode_for(o, b->top, &b->real, to); if (!nb) e = -12; }
    if (!e) e = adir ? make_parents(o, from) : copy_up(o, from, true);
    if (!e) e = make_parents(o, to);
    if (!e && exchange && !bdir) e = copy_up(o, to, true);
    bool target_lower = !e && (b->lower_top || b->lower_below || b->upper_whiteout);
    if (!e && !exchange && b->found && bdir && UPPER(o, b->top)) e = clean_upper(o, to);
    bool uncovered = !e && !exchange && !b->found && b->upper_whiteout && !(e = r_remove(&o->layer[0], to, 0));
    if (!e && !exchange && b->found && UPPER(o, b->top)) { if (r_lookup(&o->layer[0], to, tb)) memset(tb, 0, sizeof(*tb)); }
    if (!e) e = r_lookup(&o->layer[0], from, before);
    bool covers = !exchange && (a->lower_top || a->lower_below), covered = false;   /* the lower entry of the old name stays hidden: */
    if (!e && covers) {
        e = r_rename_whiteout(&o->layer[0], from, to, flags, o->uid, o->gid, rm, rr); covered = !e;   /* abi3b: by the rename itself */
        if (e == -22 || e == -95) e = r_rename(&o->layer[0], from, &o->layer[0], to, flags & 1, rm, rr);
    } else if (!e) e = r_rename(&o->layer[0], from, &o->layer[0], to, flags & 3, rm, rr);
    if (e && uncovered) whiteout_at(o, to);   /* what it hid stays hidden */
    if (!e) {
        memory_file_disk_moved(before, rm);
        if (covers && !covered) whiteout_at(o, from);
        if (adir && !exchange && target_lower) set_opaque(o, to, rm);
        if (exchange && bdir) {   /* swap the two subtrees' paths through a name nothing uses */
            rename_paths(o, to, "\x01"); rename_paths(o, from, to); rename_paths(o, "\x01", from);
        } else if (adir) rename_paths(o, from, to);
        set_path(na, to); key_link(o, na, 0, real_id(rm));
        ofill(o, rm, na, leaf_of(to), false, moved);
        if (exchange) {
            set_path(nb, from); key_link(o, nb, 0, real_id(rr));
            ofill(o, rr, nb, leaf_of(from), false, replaced);
        } else if (b->found) {
            ofill(o, &b->real, nb, leaf_of(to), false, replaced);
            if (UPPER(o, b->top) && (rr->ino || rr->first) && rr->detached) { adopt(tb->ino || tb->first ? tb : rr, rr); pin(o, nb, rr); replaced->detached = true; replaced->nlink = 0; }
            else if (UPPER(o, b->top)) { replaced->detached = false; if (rr->ino || rr->first) replaced->nlink = rr->nlink; }
            else { pin(o, nb, &b->real); replaced->detached = true; replaced->nlink = 0; }
        }
        forget_stacks(o);
    }
done:
    if (a) kfree(a, sizeof(*a));
    if (b) kfree(b, sizeof(*b));
    if (before) kfree(before, sizeof(*before));
    if (rm) kfree(rm, sizeof(*rm));
    if (rr) kfree(rr, sizeof(*rr));
    if (tb) kfree(tb, sizeof(*tb));
    return e;
}
static int o_link(struct mount* m, fat32_file_t* f, const char* path) {
    struct ovl* o = m->sb; if (!o->upper) return -30;
    if (!strcmp(leaf_of(path), OPQ)) return -22;
    fat32_file_t* real = kalloc(sizeof(*real)); struct res* r = kalloc(sizeof(*r));
    int e = real && r ? 0 : -12;
    struct onode* n = NULL;
    if (!e) e = ensure_upper(o, f, real, &n, true);
    if (!e && n->pinned) e = -2;
    if (!e) e = resolve(o, path, r);
    if (!e && r->found) e = -17;
    if (!e) e = make_parents(o, path);
    if (!e && r->upper_whiteout) e = r_remove(&o->layer[0], path, 0);
    if (!e && (e = r_link(real, &o->layer[0], path)) && r->upper_whiteout) whiteout_at(o, path);   /* what it hid stays hidden */
    if (!e && !r_refresh(real)) { char name[FAT32_LFN_MAX + 1]; strcpy(name, f->name); ofill(o, real, n, name, false, f); }
    if (!e) forget_stacks(o);
    if (real) kfree(real, sizeof(*real));
    if (r) kfree(r, sizeof(*r));
    return e;
}
/* op: 0 get, 1 set, 2 list, 3 remove (vfs.c do_xattr checked the namespace rules and the permission) */
static int64_t o_xattr(struct mount* m, fat32_file_t* f, unsigned op, const char* name, void* value, uint64_t size, unsigned flags) {
    struct ovl* o = m->sb;
    if (op != 2 && private_name(o, name)) return -95;
    fat32_file_t* real = kalloc(sizeof(*real)); if (!real) return -12;
    struct onode* n; int64_t e = op == 1 || op == 3 ? ensure_upper(o, f, real, &n, true) : real_of(o, f, real, &n);
    if (!e && op != 2) e = r_xattr(real, op, name, value, size, flags);
    else if (!e) {   /* list without the private names */
        int64_t total = r_xattr(real, 2, NULL, NULL, 0, 1);
        if (total < 0) e = total == -95 ? 0 : total;
        else if (total > 0) {
            char* list = (void*)arena_alloc((uint64_t)total);
            if (!list) e = -12;
            else {
                int64_t got = r_xattr(real, 2, NULL, list, (uint64_t)total, 1); uint64_t need = 0;
                if (got < 0) e = got;
                else {
                    for (int64_t at = 0; at < got; at += (int64_t)strlen(list + at) + 1) if (!private_name(o, list + at)) need += strlen(list + at) + 1;
                    if (size && need > size) e = -34;
                    else {
                        if (size) { uint64_t put = 0; for (int64_t at = 0; at < got; at += (int64_t)strlen(list + at) + 1) if (!private_name(o, list + at)) { unsigned l = strlen(list + at) + 1; memcpy((char*)value + put, list + at, l); put += l; } }
                        e = (int64_t)need;
                    }
                }
                arena_free((uint64_t)list, (uint64_t)total);
            }
        }
    }
    if (op == 1 || op == 3) { if (e >= 0 && !r_refresh(real)) { char nm[FAT32_LFN_MAX + 1]; strcpy(nm, f->name); ofill(o, real, n, nm, false, f); } }
    kfree(real, sizeof(*real)); return e;
}
const struct mount_ops overlay_mount_ops = {
    .name = "overlay", .flags = MOUNT_POSIX | MOUNT_USERNS,
    .mount = o_mount, .unmount = o_unmount, .sync = o_sync, .statfs = o_statfs, .remount = o_remount,
    .lookup = o_lookup, .refresh = o_refresh, .read = o_read, .write = o_write, .truncate = o_truncate, .readdir = o_readdir,
    .create = o_create, .unlink = o_unlink, .release = o_release, .rename = o_rename, .link = o_link, .setattr = o_setattr,
    .fsync = o_fsync, .fallocate = o_fallocate, .xattr = o_xattr, .max_file_size = 0x7FFFFFFFFFFFFFFFULL,
    .cache = o_cache, .open = o_open,
};
