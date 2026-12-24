/* tmpfs: an in-memory POSIX filesystem (mount -t tmpfs, also devtmpfs-style /dev trees in containers, mqueue-less
 * /dev/shm, the upper and work directories of overlay mounts).
 *
 * Every inode lives in kernel memory (kalloc); a regular file's data is a swappable shared-memory file (shmem.c
 * memory_file, as /dev/shm and memfd), which the mount layer hands out as the page cache of the file (mount_ops.cache):
 * read/write/mmap use those pages directly, reclaim swaps them, memory cgroups are charged for them (shmem kind).
 * Directories, symlinks, device nodes, FIFOs and sockets, hard links, rename (NOREPLACE/EXCHANGE/WHITEOUT), xattrs in
 * the trusted./security./user. namespaces (overlayfs keeps its markers here), and the mount options of Linux tmpfs:
 * size= (bytes, k/m/g or %), nr_inodes=, mode=, uid=, gid=, noswap, huge=never|within_size|advise|always (no huge pages
 * here: accepted as the request, always 4 KiB pages), inode64/inode32. Unknown options are EINVAL, as Linux.
 * Locking: the big kernel lock (every mount_ops entry runs under it). */
#include "native.h"
#include "mount.h"
#include "swap.h"
#include "../../kernel/string.h"

#define S_IFMT 0170000
#define S_IFDIR 0040000
#define S_IFREG 0100000
#define S_IFLNK 0120000
#define S_IFCHR 0020000
#define S_IFIFO 0010000
#define PAGE 4096ULL
#define HASH 256

struct txattr { struct txattr* next; uint32_t size; uint16_t name_length; char data[]; };   /* name NUL value */
struct tdirent;
struct tnode {
    struct tnode* hash_next;
    uint32_t ino, mode, uid, gid, nlink, rdev, generation;
    uint32_t iflags;                      /* abi3b: FS_IOC_SETFLAGS bits (IMMUTABLE APPEND NODUMP NOATIME), as Linux shmem keeps them */
    int64_t atime, mtime, ctime, btime;
    struct tnode* parent;                 /* directories */
    struct tdirent *entries, *last;       /* directories: children in creation order */
    uint64_t next_cookie;
    char* target;                         /* symlinks (kalloc'd, NUL-terminated) */
    struct memory_file* data;             /* regular files: shmem pages */
    struct txattr* xattrs;
    bool detached;
};
struct tdirent { struct tdirent* next; struct tnode* node; uint64_t cookie; char name[]; };
struct tsb {
    struct tnode* table[HASH];
    struct tnode* root;
    uint32_t next_ino, inodes;
    uint64_t max_inodes, max_bytes;       /* 0: no limit */
    struct memory_quota quota;            /* data pages against size= (shmem.c charges every page a file holds) */
    bool noswap;
    char huge[16];
};
static uint64_t now_ns(void) { return native_realtime_ns(); }
static struct tnode* node_by_ino(struct tsb* sb, uint32_t ino) {
    for (struct tnode* n = sb->table[ino % HASH]; n; n = n->hash_next) if (n->ino == ino) return n;
    return NULL;
}
static struct tnode* node_new(struct tsb* sb, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t rdev) {
    if (sb->max_inodes && sb->inodes >= sb->max_inodes) return NULL;
    struct tnode* n = kalloc(sizeof(*n)); if (!n) return NULL;
    memset(n, 0, sizeof(*n));
    n->ino = sb->next_ino++; if (!sb->next_ino) sb->next_ino = 2;
    n->mode = mode; n->uid = uid; n->gid = gid; n->rdev = rdev; n->nlink = (mode & S_IFMT) == S_IFDIR ? 2 : 1;
    n->atime = n->mtime = n->ctime = n->btime = (int64_t)now_ns(); n->next_cookie = 3;
    n->hash_next = sb->table[n->ino % HASH]; sb->table[n->ino % HASH] = n; sb->inodes++;
    return n;
}
static void node_free(struct tsb* sb, struct tnode* n) {
    for (struct tnode** link = &sb->table[n->ino % HASH]; *link; link = &(*link)->hash_next) if (*link == n) { *link = n->hash_next; break; }
    if (n->target) kfree(n->target, strlen(n->target) + 1);
    if (n->data) { memory_quota_detach(n->data); memory_file_release(n->data); }
    while (n->xattrs) { struct txattr* x = n->xattrs; n->xattrs = x->next; kfree(x, sizeof(*x) + x->name_length + 1 + x->size); }
    kfree(n, sizeof(*n)); sb->inodes--;
}
static uint64_t data_size(const struct tnode* n) {
    if (n->target) return strlen(n->target);
    return n->data ? n->data->size : 0;
}
static void fill(struct tsb* sb, struct tnode* n, const char* name, fat32_file_t* f) {
    (void)sb;
    memset(f, 0, sizeof(*f));
    f->first = n->ino; f->dir_lba = n == sb->root ? MOUNT_ROOT_LBA : n->ino + 1;
    f->is_dir = (n->mode & S_IFMT) == S_IFDIR; f->size = f->is_dir ? 0 : data_size(n);
    f->mode = n->mode; f->nlink = n->nlink; f->rdev = n->rdev; f->uid = n->uid; f->gid = n->gid;
    f->ino = n->ino; f->generation = n->generation; f->iflags = n->iflags;
    f->blocks = n->data ? (n->data->pages * 8) : 0;
    f->atime = n->atime; f->mtime = n->mtime; f->ctime = n->ctime; f->btime = n->btime;
    if (name) { strncpy(f->name, name, FAT32_LFN_MAX); f->name[FAT32_LFN_MAX] = 0; }
    f->detached = n->detached;
}
static struct tnode* child(struct tnode* dir, const char* name, unsigned length, struct tdirent** entry) {
    for (struct tdirent* e = dir->entries; e; e = e->next)
        if (strlen(e->name) == length && !memcmp(e->name, name, length)) { if (entry) *entry = e; return e->node; }
    return NULL;
}
/* Walk a mount-relative path: the node itself, or with `parent_only` its parent and the leaf name. */
static int walk(struct tsb* sb, const char* path, bool parent_only, struct tnode** out, const char** leaf, unsigned* leaf_length) {
    struct tnode* n = sb->root; const char* p = path;
    for (;;) {
        while (*p == '/') p++;
        const char* part = p; while (*p && *p != '/') p++;
        unsigned length = (unsigned)(p - part);
        const char* rest = p; while (*rest == '/') rest++;
        if (!length) { *out = n; if (parent_only) return -17; return 0; }
        if (length > 255) return -36;
        if ((n->mode & S_IFMT) != S_IFDIR) return -20;
        if (parent_only && !*rest) { *out = n; *leaf = part; *leaf_length = length; return 0; }
        struct tnode* c = child(n, part, length, NULL);
        if (!c) return -2;
        n = c;
        if (!*rest) { *out = n; return 0; }
    }
}
static int link_entry(struct tnode* dir, struct tnode* node, const char* name, unsigned length) {
    struct tdirent* e = kalloc(sizeof(*e) + length + 1); if (!e) return -12;
    e->node = node; e->cookie = dir->next_cookie++; memcpy(e->name, name, length); e->name[length] = 0; e->next = NULL;
    if (dir->last) dir->last->next = e; else dir->entries = e;
    dir->last = e;
    dir->mtime = dir->ctime = (int64_t)now_ns();
    return 0;
}
static void unlink_entry(struct tnode* dir, struct tdirent* entry) {
    struct tdirent* previous = NULL;
    for (struct tdirent* e = dir->entries; e; previous = e, e = e->next) if (e == entry) {
        if (previous) previous->next = e->next; else dir->entries = e->next;
        if (dir->last == e) dir->last = previous;
        break;
    }
    kfree(entry, sizeof(*entry) + strlen(entry->name) + 1);
    dir->mtime = dir->ctime = (int64_t)now_ns();
}
static bool empty_dir(struct tnode* n) { return !n->entries; }

/* ---- mount ---- */
static bool parse_size(const char* value, uint64_t* bytes) {
    uint64_t v = 0; const char* p = value;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') { if (v > (~0ULL - 9) / 10) return false; v = v * 10 + (uint64_t)(*p++ - '0'); }
    unsigned shift = 0;
    if (*p == 'k' || *p == 'K') shift = 10; else if (*p == 'm' || *p == 'M') shift = 20; else if (*p == 'g' || *p == 'G') shift = 30;
    else if (*p == 't' || *p == 'T') shift = 40;
    else if (*p == '%') { if (v > 100) return false; *bytes = memory_total_pages() * PAGE / 100 * v; return !p[1]; }
    if (shift) { if (v > (~0ULL >> shift)) return false; v <<= shift; p++; }
    if (*p) return false;
    *bytes = v; return true;
}
static bool parse_number(const char* value, uint64_t* out, unsigned base) {
    uint64_t v = 0; const char* p = value;
    if (!*p) return false;
    for (; *p; p++) {
        unsigned d = *p >= '0' && *p <= '9' ? (unsigned)(*p - '0') : 99;
        if (d >= base || v > (~0ULL - d) / base) return false;
        v = v * base + d;
    }
    *out = v; return true;
}
static int apply_options(struct mount* m, struct tsb* sb, char* options, bool remount) {
    char* cursor = options; char key[32], value[64];
    uint64_t max_bytes = sb->max_bytes, max_inodes = sb->max_inodes; uint32_t mode = sb->root ? sb->root->mode : S_IFDIR | 01777;
    uint32_t uid = sb->root ? sb->root->uid : mount_current_uid(), gid = sb->root ? sb->root->gid : mount_current_gid();
    bool noswap = sb->noswap; char huge[16]; strcpy(huge, sb->huge[0] ? sb->huge : "never");
    while (mount_option(&cursor, key, sizeof(key), value, sizeof(value))) {
        uint64_t v;
        if (!strcmp(key, "size")) { if (!parse_size(value, &v)) return -22; max_bytes = v; }
        else if (!strcmp(key, "nr_blocks")) { if (!parse_size(value, &v) || v > (~0ULL / PAGE)) return -22; max_bytes = v * PAGE; }
        else if (!strcmp(key, "nr_inodes")) { if (!parse_size(value, &v) || v > 0xFFFFFFF0ULL) return -22; max_inodes = v; }
        else if (!strcmp(key, "mode")) { if (remount || !parse_number(value, &v, 8) || v > 07777) return -22; mode = S_IFDIR | (uint32_t)v; }
        else if (!strcmp(key, "uid")) { uint32_t k; if (remount || !parse_number(value, &v, 10) || v > 0xFFFFFFFEULL || !credentials_kernel_from_visible((uint32_t)v, false, &k)) return -22; uid = k; }
        else if (!strcmp(key, "gid")) { uint32_t k; if (remount || !parse_number(value, &v, 10) || v > 0xFFFFFFFEULL || !credentials_kernel_from_visible((uint32_t)v, true, &k)) return -22; gid = k; }
        else if (!strcmp(key, "noswap")) { if (remount && !noswap) return -22; noswap = true; }
        else if (!strcmp(key, "huge")) {
            if (strcmp(value, "never") && strcmp(value, "always") && strcmp(value, "within_size") && strcmp(value, "advise") && strcmp(value, "deny") && strcmp(value, "force")) return -22;
            strcpy(huge, value);
        }
        else if (!strcmp(key, "inode64") || !strcmp(key, "inode32") || !strcmp(key, "mpol") || !strcmp(key, "quota") || !strcmp(key, "noquota")) {}
        else return -22;   /* Linux tmpfs: unknown parameter */
    }
    if (remount && max_inodes && sb->inodes > max_inodes) return -22;
    if (remount && max_bytes && sb->quota.used > max_bytes / PAGE) return -22;
    sb->max_bytes = max_bytes; sb->max_inodes = max_inodes; sb->noswap = noswap; strcpy(sb->huge, huge);
    sb->quota.limit = max_bytes ? max_bytes / PAGE : 0;
    if (!sb->root) {
        sb->root = node_new(sb, mode, uid, gid, 0);
        if (!sb->root) return -12;
        sb->root->parent = sb->root;
    }
    /* /proc/mounts shows what Linux shows: size and nr_inodes only when limited, mode/uid/gid when not the defaults */
    char* o = m->options; o[0] = 0; char number[24];
    if (max_bytes) { strcat(o, "size="); number64(max_bytes / 1024, number); strcat(o, number); strcat(o, "k"); }
    if (max_inodes) { if (o[0]) strcat(o, ","); strcat(o, "nr_inodes="); number64(max_inodes, number); strcat(o, number); }
    if ((sb->root->mode & 07777) != 01777) { if (o[0]) strcat(o, ","); strcat(o, "mode="); char oct[8]; unsigned v = sb->root->mode & 07777, k = 0; char rev[8]; do { rev[k++] = (char)('0' + (v & 7)); v >>= 3; } while (v); for (unsigned i = 0; i < k; i++) oct[i] = rev[k - 1 - i]; oct[k] = 0; strcat(o, oct); }
    if (sb->root->uid) { if (o[0]) strcat(o, ","); strcat(o, "uid="); number64(credentials_visible_id(sb->root->uid, false), number); strcat(o, number); }
    if (sb->root->gid) { if (o[0]) strcat(o, ","); strcat(o, "gid="); number64(credentials_visible_id(sb->root->gid, true), number); strcat(o, number); }
    if (noswap) { if (o[0]) strcat(o, ","); strcat(o, "noswap"); }
    strcat(o, o[0] ? ",inode64" : "inode64");
    return 0;
}
static int t_mount(struct mount* m, char* options) {
    struct tsb* sb = kalloc(sizeof(*sb)); if (!sb) return -12;
    memset(sb, 0, sizeof(*sb)); sb->next_ino = 1;
    int e = apply_options(m, sb, options, false);
    if (e) { if (sb->root) node_free(sb, sb->root); kfree(sb, sizeof(*sb)); return e; }
    m->sb = sb; return 0;
}
static int t_unmount(struct mount* m, bool force) {
    (void)force; struct tsb* sb = m->sb; if (!sb) return 0;
    for (unsigned i = 0; i < HASH; i++)
        while (sb->table[i]) {
            struct tnode* n = sb->table[i];
            while (n->entries) { struct tdirent* e = n->entries; n->entries = e->next; kfree(e, sizeof(*e) + strlen(e->name) + 1); }
            node_free(sb, n);
        }
    kfree(sb, sizeof(*sb)); m->sb = NULL; return 0;
}
static int t_sync(struct mount* m) { (void)m; return 0; }
static int t_statfs(struct mount* m, struct mount_statfs* s) {
    struct tsb* sb = m->sb;
    s->type = 0x01021994; s->block_size = PAGE; s->name_max = 255;
    uint64_t total = sb->max_bytes ? sb->max_bytes / PAGE : memory_total_pages() / 2;
    s->blocks = total; s->free = s->available = total > sb->quota.used ? total - sb->quota.used : 0;
    uint64_t inodes = sb->max_inodes ? sb->max_inodes : memory_total_pages() / 2;
    s->files = inodes; s->free_files = inodes > sb->inodes ? inodes - sb->inodes : 0;
    return 0;
}
static int t_remount(struct mount* m, uint64_t flags, char* options) { (void)flags; return apply_options(m, m->sb, options, true); }

/* ---- lookups ---- */
static int t_lookup(struct mount* m, const char* path, fat32_file_t* out) {
    struct tsb* sb = m->sb; struct tnode* n;
    int e = walk(sb, path, false, &n, NULL, NULL); if (e) return e;
    const char* leaf = path + strlen(path); while (leaf > path && leaf[-1] != '/') leaf--;
    fill(sb, n, *path ? leaf : NULL, out); return 0;
}
static int t_refresh(struct mount* m, fat32_file_t* f) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, f->first);
    if (!n || n->generation != f->generation) return -2;
    char name[FAT32_LFN_MAX + 1]; strcpy(name, f->name);
    fill(sb, n, name, f); return 0;
}
static int64_t t_read(struct mount* m, fat32_file_t* f, uint64_t offset, uint64_t length, void* buffer) {
    struct tnode* n = node_by_ino(m->sb, f->first); if (!n) return -5;
    if ((n->mode & S_IFMT) == S_IFDIR) return -21;
    uint64_t size = data_size(n);
    if (offset >= size) return 0;
    if (length > size - offset) length = size - offset;
    if (n->target) { memcpy(buffer, n->target + offset, length); return (int64_t)length; }
    uint64_t done = 0;
    while (done < length) {
        uint64_t at = offset + done, part = PAGE - (at & (PAGE - 1)); if (part > length - done) part = length - done;
        uint64_t frame = memory_file_page(n->data, at / PAGE, false);
        if (frame) memcpy((uint8_t*)buffer + done, (uint8_t*)phys_to_virt(frame) + (at & (PAGE - 1)), part);
        else memset((uint8_t*)buffer + done, 0, part);   /* a hole */
        done += part;
    }
    return (int64_t)done;
}
static struct memory_file* data_of(struct tsb* sb, struct tnode* n) {
    if (!n->data) {
        n->data = memory_file_create(0); if (!n->data) return NULL;
        if (!sb->noswap) memory_file_swappable(n->data);
        n->data->quota = &sb->quota;
    }
    return n->data;
}
static int64_t t_write(struct mount* m, fat32_file_t* f, uint64_t offset, uint64_t length, const void* buffer) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, f->first); if (!n || (n->mode & S_IFMT) != S_IFREG) return -5;
    struct memory_file* d = data_of(sb, n); if (!d) return -12;
    uint64_t done = 0;
    while (done < length) {
        uint64_t at = offset + done, part = PAGE - (at & (PAGE - 1)); if (part > length - done) part = length - done;
        uint64_t frame = memory_file_page(d, at / PAGE, true); if (!frame) return done ? (int64_t)done : memory_quota_full(d) ? -28 : -12;
        memcpy((uint8_t*)phys_to_virt(frame) + (at & (PAGE - 1)), (const uint8_t*)buffer + done, part);
        if (at + part > d->size) d->size = at + part;
        done += part;
    }
    n->mtime = n->ctime = (int64_t)now_ns(); fill(sb, n, f->name, f);
    return (int64_t)done;
}
static int t_truncate(struct mount* m, fat32_file_t* f, uint64_t size) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, f->first); if (!n) return -5;
    if ((n->mode & S_IFMT) != S_IFREG) return (n->mode & S_IFMT) == S_IFDIR ? -21 : -22;
    struct memory_file* d = data_of(sb, n); if (!d) return -12;
    if (d->size != size) { int e = memory_file_truncate(d, size); if (e) return e; }
    n->mtime = n->ctime = (int64_t)now_ns(); fill(sb, n, f->name, f); return 0;
}
static int t_readdir(struct mount* m, const fat32_file_t* dir, uint64_t* cookie, fat32_file_t* out) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, dir->first); if (!n) return -5;
    if ((n->mode & S_IFMT) != S_IFDIR) return -20;
    for (struct tdirent* e = n->entries; e; e = e->next)
        if (e->cookie > *cookie) { *cookie = e->cookie; fill(sb, e->node, e->name, out); return 1; }
    return 0;
}
static int t_create(struct mount* m, const char* path, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t rdev, const char* target, fat32_file_t* out) {
    struct tsb* sb = m->sb; struct tnode* dir; const char* leaf; unsigned length;
    int e = walk(sb, path, true, &dir, &leaf, &length); if (e) return e;
    if ((dir->mode & S_IFMT) != S_IFDIR) return -20;
    if (dir->detached) return -2;
    if ((length == 1 && leaf[0] == '.') || (length == 2 && leaf[0] == '.' && leaf[1] == '.')) return -17;
    if (child(dir, leaf, length, NULL)) return -17;
    uint32_t type = mode & S_IFMT; if (!type) mode |= S_IFREG;
    struct tnode* n = node_new(sb, mode, uid, gid, rdev); if (!n) return -28;
    if (type == S_IFLNK) {
        unsigned size = target ? strlen(target) : 0;
        if (!size || size >= 4096) { node_free(sb, n); return size ? -36 : -2; }
        n->target = kalloc(size + 1); if (!n->target) { node_free(sb, n); return -12; }
        memcpy(n->target, target, size + 1);
    }
    if (type == S_IFDIR) n->parent = dir;
    if ((e = link_entry(dir, n, leaf, length))) { node_free(sb, n); return e; }
    if (type == S_IFDIR) dir->nlink++;
    fill(sb, n, NULL, out); memcpy(out->name, leaf, length); out->name[length] = 0;
    return 0;
}
static int t_unlink(struct mount* m, const char* path, int directory, fat32_file_t* victim) {
    struct tsb* sb = m->sb; struct tnode* dir; const char* leaf; unsigned length;
    int e = walk(sb, path, true, &dir, &leaf, &length); if (e) return e == -17 ? -16 : e;
    struct tdirent* entry; struct tnode* n = child(dir, leaf, length, &entry); if (!n) return -2;
    bool is_dir = (n->mode & S_IFMT) == S_IFDIR;
    if (directory == 1 && !is_dir) return -20;
    if (directory == 0 && is_dir) return -21;
    if (is_dir && !empty_dir(n)) return -39;
    char name[256]; memcpy(name, leaf, length); name[length] = 0;
    unlink_entry(dir, entry);
    if (is_dir) { n->nlink = 0; dir->nlink--; } else n->nlink--;
    n->ctime = (int64_t)now_ns();
    fill(sb, n, name, victim);
    if (!n->nlink) { n->detached = true; victim->detached = true; }   /* release() frees it after its last user */
    return 0;
}
static int t_release(struct mount* m, fat32_file_t* f) {
    struct tsb* sb = m->sb; if (!sb) return 0;
    struct tnode* n = node_by_ino(sb, f->first);
    if (n && n->generation == f->generation && !n->nlink && n != sb->root) node_free(sb, n);
    return 0;
}
static bool ancestor_of(struct tnode* a, struct tnode* n) {   /* a is n or above it */
    for (unsigned depth = 0; depth < 4096; depth++) { if (n == a) return true; if (n->parent == n || !n->parent) return false; n = n->parent; }
    return true;
}
static int t_rename(struct mount* m, const char* from, const char* to, unsigned flags, fat32_file_t* moved, fat32_file_t* replaced) {
    struct tsb* sb = m->sb; struct tnode *sdir, *tdir; const char *sl, *tl; unsigned sn, tn;
    if (flags & ~7u) return -22;
    if ((flags & 2) && (flags & 5)) return -22;   /* EXCHANGE with NOREPLACE or WHITEOUT */
    int e = walk(sb, from, true, &sdir, &sl, &sn); if (e) return e == -17 ? -16 : e;
    if ((e = walk(sb, to, true, &tdir, &tl, &tn))) return e == -17 ? -16 : e;
    if ((tdir->mode & S_IFMT) != S_IFDIR) return -20;
    struct tdirent *se, *te = NULL; struct tnode* source = child(sdir, sl, sn, &se); if (!source) return -2;
    struct tnode* target = child(tdir, tl, tn, &te);
    bool sdirectory = (source->mode & S_IFMT) == S_IFDIR;
    memset(replaced, 0, sizeof(*replaced));
    if (target == source) { fill(sb, source, tl, moved); return 0; }   /* the same inode: nothing to do */
    if ((flags & 1) && target) return -17;
    if ((flags & 2) && !target) return -2;
    if (sdirectory && ancestor_of(source, tdir)) return -22;            /* into itself */
    if (target && (target->mode & S_IFMT) == S_IFDIR && ancestor_of(target, sdir) && (flags & 2)) return -22;
    char tname[256]; memcpy(tname, tl, tn); tname[tn] = 0;
    char sname[256]; memcpy(sname, sl, sn); sname[sn] = 0;
    if (flags & 2) {   /* RENAME_EXCHANGE: swap the two entries */
        bool tdirectory = (target->mode & S_IFMT) == S_IFDIR;
        se->node = target; te->node = source;
        if (sdirectory) source->parent = tdir;
        if (tdirectory) target->parent = sdir;
        if (sdirectory != tdirectory) { if (sdirectory) { sdir->nlink--; tdir->nlink++; } else { tdir->nlink--; sdir->nlink++; } }
        source->ctime = target->ctime = sdir->mtime = tdir->mtime = (int64_t)now_ns();
        fill(sb, source, tname, moved); fill(sb, target, sname, replaced);
        return 0;
    }
    struct tnode* whiteout = NULL;
    if (flags & 4) { whiteout = node_new(sb, S_IFCHR, source->uid, source->gid, 0); if (!whiteout) return -28; }
    if (target) {
        bool tdirectory = (target->mode & S_IFMT) == S_IFDIR;
        if (sdirectory && !tdirectory) { if (whiteout) node_free(sb, whiteout); return -20; }
        if (!sdirectory && tdirectory) { if (whiteout) node_free(sb, whiteout); return -21; }
        if (tdirectory && !empty_dir(target)) { if (whiteout) node_free(sb, whiteout); return -39; }
    }
    /* the new entries first: without memory for them nothing has changed yet */
    if ((e = link_entry(tdir, source, tname, tn))) { if (whiteout) node_free(sb, whiteout); return e; }
    if (whiteout && (e = link_entry(sdir, whiteout, sname, sn))) {   /* RENAME_WHITEOUT: a 0:0 char device */
        unlink_entry(tdir, tdir->last); node_free(sb, whiteout); return e;
    }
    if (target) {
        bool tdirectory = (target->mode & S_IFMT) == S_IFDIR;
        fill(sb, target, tname, replaced);
        unlink_entry(tdir, te);
        if (tdirectory) { target->nlink = 0; tdir->nlink--; } else target->nlink--;
        if (!target->nlink) { target->detached = true; replaced->detached = true; }
    }
    unlink_entry(sdir, se);
    if (sdirectory && sdir != tdir) { sdir->nlink--; tdir->nlink++; source->parent = tdir; }
    source->ctime = (int64_t)now_ns();
    fill(sb, source, tname, moved);
    return 0;
}
static int t_link(struct mount* m, fat32_file_t* f, const char* path) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, f->first); if (!n) return -2;
    if ((n->mode & S_IFMT) == S_IFDIR) return -1;
    if (!n->nlink) return -2;                     /* an unlinked file cannot get a name again (no O_TMPFILE here) */
    if (n->nlink >= 0xFFFFFFF0U) return -31;
    struct tnode* dir; const char* leaf; unsigned length;
    int e = walk(sb, path, true, &dir, &leaf, &length); if (e) return e;
    if (child(dir, leaf, length, NULL)) return -17;
    if ((e = link_entry(dir, n, leaf, length))) return e;
    n->nlink++; n->ctime = (int64_t)now_ns(); fill(sb, n, f->name, f);
    return 0;
}
static int t_setattr(struct mount* m, fat32_file_t* f, const struct mount_attr* a) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, f->first); if (!n) return -2;
    if (a->valid & MOUNT_ATTR_SIZE) { int e = t_truncate(m, f, a->size); if (e) return e; }
    if (a->valid & EXT4_ATTR_MODE) n->mode = (n->mode & S_IFMT) | (a->mode & 07777);
    if (a->valid & EXT4_ATTR_UID) n->uid = a->uid;
    if (a->valid & EXT4_ATTR_GID) n->gid = a->gid;
    if (a->valid & EXT4_ATTR_ATIME) n->atime = a->atime;
    if (a->valid & EXT4_ATTR_MTIME) n->mtime = a->mtime;
    if (a->valid & EXT4_ATTR_FLAGS) n->iflags = a->iflags & 0xF0U;   /* abi3b */
    n->ctime = a->valid & EXT4_ATTR_CTIME ? a->ctime : (int64_t)now_ns();
    fill(sb, n, f->name, f); return 0;
}
static int t_fsync(struct mount* m, fat32_file_t* f) { (void)m; (void)f; return 0; }
static int t_fallocate(struct mount* m, fat32_file_t* f, unsigned mode, uint64_t offset, uint64_t length) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, f->first); if (!n || (n->mode & S_IFMT) != S_IFREG) return -19;
    struct memory_file* d = data_of(sb, n); if (!d) return -12;
    if (mode == 3) return memory_file_punch(d, offset, length);   /* PUNCH_HOLE | KEEP_SIZE */
    if (mode & ~1u) return -95;
    if (length > ~0ULL - offset) return -27;
    uint64_t end = offset + length;
    if (!memory_quota_room(d, offset / PAGE, (end - 1) / PAGE + 1)) return -28;   /* all of it or nothing */
    for (uint64_t page = offset / PAGE; page * PAGE < end; page++) if (!memory_file_page(d, page, true)) return -28;
    if (!(mode & 1) && end > d->size) d->size = end;
    n->ctime = (int64_t)now_ns(); fill(sb, n, f->name, f); return 0;
}
/* op: 0 get, 1 set, 2 list, 3 remove; vfs.c do_xattr checked the permission. No POSIX ACLs here (system.*: EOPNOTSUPP). */
static int64_t t_xattr(struct mount* m, fat32_file_t* f, unsigned op, const char* name, void* value, uint64_t size, unsigned flags) {
    struct tsb* sb = m->sb; struct tnode* n = node_by_ino(sb, f->first); if (!n) return -2;
    if (op == 2) {
        uint64_t need = 0;
        for (struct txattr* x = n->xattrs; x; x = x->next) need += x->name_length + 1;
        if (!size) return (int64_t)need;
        if (need > size) return -34;
        uint64_t at = 0;
        for (struct txattr* x = n->xattrs; x; x = x->next) { memcpy((char*)value + at, x->data, x->name_length + 1); at += x->name_length + 1; }
        return (int64_t)need;
    }
    if (strncmp(name, "user.", 5) && strncmp(name, "trusted.", 8) && strncmp(name, "security.", 9)) return -95;
    unsigned length = strlen(name);
    struct txattr** link = &n->xattrs;
    while (*link && ((*link)->name_length != length || memcmp((*link)->data, name, length))) link = &(*link)->next;
    struct txattr* x = *link;
    if (op == 0) {
        if (!x) return -61;
        if (!size) return x->size;
        if (x->size > size) return -34;
        memcpy(value, x->data + x->name_length + 1, x->size); return x->size;
    }
    if (op == 3) {
        if (!x) return -61;
        *link = x->next; kfree(x, sizeof(*x) + x->name_length + 1 + x->size); n->ctime = (int64_t)now_ns(); return 0;
    }
    if ((flags & 1) && x) return -17;     /* XATTR_CREATE */
    if ((flags & 2) && !x) return -61;    /* XATTR_REPLACE */
    if (size > 65536) return -7;
    struct txattr* y = kalloc(sizeof(*y) + length + 1 + size); if (!y) return -28;
    y->size = (uint32_t)size; y->name_length = (uint16_t)length; memcpy(y->data, name, length + 1); memcpy(y->data + length + 1, value, size);
    if (x) { y->next = x->next; *link = y; kfree(x, sizeof(*x) + x->name_length + 1 + x->size); }
    else { y->next = NULL; *link = y; }
    n->ctime = (int64_t)now_ns();
    return 0;
}
/* The page cache of a regular file is its data (shmem.c asks through mount.c's mount_file_cache). */
static struct memory_file* t_cache(struct mount* m, const fat32_file_t* f, bool create) {
    struct tsb* sb = m->sb; if (!sb) return NULL;
    struct tnode* n = node_by_ino(sb, f->first);
    if (!n || n->generation != f->generation || (n->mode & S_IFMT) != S_IFREG) return NULL;
    /* a lookup (create false) finds the cache only while something besides the inode uses it: an unused unlinked
     * file is then free to go (kernel.c disk_inode_live, orphan collection) */
    struct memory_file* d = create ? data_of(sb, n) : n->data && n->data->references > 1 ? n->data : NULL; if (!d) return NULL;
    d->disk = *f; return d;
}
const struct mount_ops tmpfs_mount_ops = {
    .name = "tmpfs", .flags = MOUNT_POSIX | MOUNT_USERNS,
    .mount = t_mount, .unmount = t_unmount, .sync = t_sync, .statfs = t_statfs, .remount = t_remount,
    .lookup = t_lookup, .refresh = t_refresh, .read = t_read, .write = t_write, .truncate = t_truncate, .readdir = t_readdir,
    .create = t_create, .unlink = t_unlink, .release = t_release, .rename = t_rename, .link = t_link, .setattr = t_setattr,
    .fsync = t_fsync, .fallocate = t_fallocate, .xattr = t_xattr, .cache = t_cache, .max_file_size = 0x7FFFFFFFFFFFFFFFULL,
};
