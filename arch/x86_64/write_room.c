/* "Disk full" at write(2) time (games round: an installer on a nearly full volume must be told so).
 *
 * The page cache (shmem.c) takes a write into memory and allocates the file's blocks or clusters at write-back.
 * A program that wrote more than the volume has room for was therefore told "written" until write-back failed;
 * the data that could not be written stayed in memory ("dirty data retained"), the program kept writing, and the
 * machine ran out of memory - measured: 3 GB taken for a 1 GiB volume on a 2 GiB guest, then the OOM killer.
 *
 * kernel.c asks disk_write_room() before it takes a write to a regular disk file:
 *  1. A file whose write-back already failed for lack of space takes nothing more until that data could be written
 *     (another try is made first: room may have been made meanwhile). The caller gets ENOSPC.
 *  2. A write that makes the file longer is counted against the free space of its volume. Counting is cheap: per
 *     volume a budget of bytes that may still be taken without looking; when it is used up the free count is read
 *     (the filesystem's own, no scan) and compared with what the page cache still has to write. Only when that is
 *     tight is everything written back first, so the comparison is exact; then the write is cut to what fits (a short
 *     write, as POSIX allows) or refused with ENOSPC.
 * Not counted, on purpose: stores through a shared mapping into holes, fallocate (it allocates at once and fails by
 * itself), metadata. They can still make a write-back fail; rule 1 then stops the file after at most the cache's
 * dirty limit, instead of never. FUSE and other write-through mounts answer each write themselves and are skipped. */
#include "mount.h"
#include "../../kernel/string.h"

#define ROOM_VOLUMES 8u
#define ROOM_BUDGET_MAX (256ULL << 20)    /* at most this much growth between two looks at the free count */
#define ROOM_KEEP (16ULL << 20)           /* the budget ends this far before the free count does */
#define ROOM_SLACK (256ULL << 10)         /* left for the metadata of the last file when a write is cut to fit */

static struct room { bool used; unsigned mount; uint64_t budget, stamp; } rooms[ROOM_VOLUMES];
static uint64_t room_clock;

/* free bytes of the volume a file is on; -1: not known or not ours to judge */
static int64_t room_free(const fat32_file_t* file) {
    if (!file->mount) {
        fat32_space_t space;
        if (fat32_stat_volume(&space)) return -1;
        return (int64_t)((uint64_t)space.free_clusters * space.cluster_bytes);
    }
    struct mount* m = mount_by_id(file->mount);
    if (!m || m->dead || !m->ops || !m->ops->statfs || (m->ops->flags & MOUNT_FUSE) || (m->flags & MS_SYNCHRONOUS)) return -1;
    struct mount_statfs s; memset(&s, 0, sizeof(s));
    if (m->ops->statfs(m, &s) || !s.block_size) return -1;
    return s.available > (uint64_t)0x7FFFFFFFFFFFFFFFLL / s.block_size ? 0x7FFFFFFFFFFFFFFFLL : (int64_t)(s.available * s.block_size);
}
bool disk_posix(void);   /* vfs.c: the root is ext4 */
/* Files of this volume can have holes (ext4: the root when it is one, and the ext4 mount): a write beyond the end of a
 * file allocates the blocks it writes, not the gap before them. FAT and exFAT fill the gap, so there it all counts. */
static bool room_holes(const fat32_file_t* file) {
    if (!file->mount) return disk_posix();
    struct mount* m = mount_by_id(file->mount);
    return m && !m->dead && m->ops && (m->ops->flags & MOUNT_POSIX);
}
bool disk_file_holes(const fat32_file_t* file) { return room_holes(file); }   /* crashlog.c: core files */
static struct room* room_of(unsigned mount) {
    struct room* pick = NULL;
    for (unsigned i = 0; i < ROOM_VOLUMES; i++) if (rooms[i].used && rooms[i].mount == mount) { rooms[i].stamp = ++room_clock; return &rooms[i]; }
    for (unsigned i = 0; i < ROOM_VOLUMES && !pick; i++) if (!rooms[i].used) pick = &rooms[i];
    if (!pick) { pick = &rooms[0]; for (unsigned i = 1; i < ROOM_VOLUMES; i++) if (rooms[i].stamp < pick->stamp) pick = &rooms[i]; }   /* least recently written */
    pick->used = true; pick->mount = mount; pick->budget = 0; pick->stamp = ++room_clock;   /* a new volume starts by measuring */
    return pick;
}
/* 0: go on (*count may have been cut to what fits); -28: the volume is full. */
int disk_write_room(const fat32_file_t* file, struct memory_file* cache, uint64_t offset, uint64_t* count) {
    if (!cache || !cache->disk_backed || file->detached) return 0;   /* an unlinked file is never written back */
    if (cache->io_error == -28 && memory_file_sync(cache, 0, ~0ULL)) return -28;
    uint64_t end = offset + *count;
    if (end <= cache->size) return 0;
    uint64_t grow = end - cache->size;
    bool holes = room_holes(file);
    if (holes && grow > *count) grow = *count;                       /* a sparse write: only what is written */
    struct room* room = room_of(file->mount);
    if (room->budget >= grow) { room->budget -= grow; return 0; }
    int64_t free = room_free(file);
    if (free < 0) { room->budget = ROOM_BUDGET_MAX; return 0; }
    uint64_t pending = memory_file_dirty_total() * 4096ULL;          /* what write-back still has to place, on any volume */
    if ((uint64_t)free < pending + grow + ROOM_KEEP) {
        if (pending) memory_file_writeback(false, 0, ~0ULL);         /* tight: place it now, then the free count is exact */
        room = room_of(file->mount);                                 /* (the table may have been used while this slept) */
        if ((free = room_free(file)) < 0) { room->budget = ROOM_BUDGET_MAX; return 0; }
        if (cache->io_error == -28) return -28;                      /* this file's own data did not fit */
        end = offset + *count; grow = end > cache->size ? end - cache->size : 0;
        if (holes && grow > *count) grow = *count;
        uint64_t fits = (uint64_t)free > ROOM_SLACK ? (uint64_t)free - ROOM_SLACK : 0;
        room->budget = 0;                                            /* near the end every growing write is measured */
        if (grow <= fits) return 0;
        uint64_t cut = grow - fits;                                  /* bytes of this write that do not fit */
        if (cut >= *count || *count - cut < 4096) return -28;
        *count = (*count - cut) & ~4095ULL;                          /* a short write of whole pages; the next one is ENOSPC */
        return *count ? 0 : -28;
    }
    uint64_t budget = (uint64_t)free - pending - grow - ROOM_KEEP;
    room->budget = budget > ROOM_BUDGET_MAX ? ROOM_BUDGET_MAX : budget;
    return 0;
}
