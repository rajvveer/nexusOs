/* Production cache with deterministic partial-write and metadata failures. */
#define NEXUS_HOST_TEST 1
#define NEXUS_NATIVE64 1
#include "../kernel/types.h"
#undef NULL
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#undef NDEBUG
#include <assert.h>
#include "../arch/x86_64/shmem.c"
#include "../arch/x86_64/inode.c"

struct allocation { uint64_t address; unsigned refs; };
static struct allocation allocations[256];
static unsigned allocated, protects, writes, fail_write, grows;
static bool fail_stamp;
static uint8_t bytes[16384];
static fat32_file_t entry;
static unsigned disposed;
struct kernel_counters kstat;
bool vm_audit_on;
uint64_t frame_alloc_user(void) { return page_alloc(); }
uint64_t memory_total_pages(void) { return sizeof(allocations) / sizeof(allocations[0]); }
uint64_t native_clock_ns(void) { static uint64_t now; return ++now; }
struct cpu cpus[MAX_CPUS];
uint64_t task_set_daemon_until(uint64_t time) { (void)time; abort(); }   /* the daemon_* part of shmem.c: no such files here */
bool task_daemon_over(void) { abort(); }
bool mount_daemon_gone(unsigned mount) { (void)mount; abort(); }
bool usercopy_check(const void* kernel, uint64_t n, bool to_user) { (void)kernel; (void)n; (void)to_user; return true; }   /* uaccess.c: hardened usercopy */
uint64_t uaccess_copy(void* to, const void* from, uint64_t n) { memcpy(to, from, n); return 0; }
uint64_t uaccess_clear(void* to, uint64_t n) { memset(to, 0, n); return 0; }
void spin_acquire(volatile int* lock) { assert(!*lock); *lock = 1; }
void spin_release(volatile int* lock) { assert(*lock == 1); *lock = 0; }
bool memory_pressure(void) { return false; }
bool signals_interrupt_pending(void) { return false; }
bool signals_fatal_pending(void) { return false; }
bool task_exiting(void) { return false; }
bool task_in_user_access(void) { return false; }
uint64_t task_starved(void) { return 0; }
/* Files of a FUSE daemon take a path of their own (shmem.c daemon_*); this test has none. */
bool mount_waits_for_daemon(const fat32_file_t* file) { (void)file; return false; }
void native_daemon_flush(bool now) { (void)now; abort(); }
int task_wait_channel_killable(void* channel) { (void)channel; abort(); }
void task_wake_channel(void* channel) { (void)channel; abort(); }
void* kalloc(uint64_t size) { (void)size; abort(); }
void kfree(void* object, uint64_t size) { (void)object; (void)size; abort(); }
bool swap_file_busy(const struct memory_file* file) { (void)file; return false; }
bool swap_writable(void) { return false; }
void reclaim_wake(void) { abort(); }
bool reclaim_direct(unsigned pages) { (void)pages; abort(); }
bool reclaim_oom_hopeless(void) { abort(); }
void swap_free(uint64_t value) { (void)value; abort(); }
uint64_t swap_read(uint64_t value, bool may_oom, int* error) { (void)value; (void)may_oom; (void)error; abort(); }
uint64_t swap_out_page(uint64_t frame, bool dirty) { (void)frame; (void)dirty; abort(); }
void memory_file_audit_free(struct memory_file* file) { (void)file; abort(); }
volatile bool memcg_on; struct cgroup* volatile memcg_scope;   /* cgroup.c: no control groups here */
void memory_frame_memcg_kind(uint64_t frame, unsigned kind) { (void)frame; (void)kind; abort(); }
bool memory_frame_in_memcg_scope(uint64_t frame) { (void)frame; abort(); }
struct memory_file* mount_file_cache(const fat32_file_t* disk, bool create) { (void)disk; (void)create; return NULL; }   /* mount.c: no filesystem with its own cache */
uint32_t audit_sum(const void* data, uint64_t count) { (void)data; (void)count; abort(); }
void audit_report(const char* what, const char* name, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    (void)what; (void)name; (void)a; (void)b; (void)c; (void)d; abort();
}
void memory_file_invalidate_range(struct memory_file* file, uint64_t first, uint64_t last) {
    (void)file; (void)first; (void)last; abort();
}
static uint8_t run_buffer[RUN_BUFFER_PAGES * PAGE];
uint64_t arena_alloc(uint64_t count) { assert(count == sizeof(run_buffer)); return (uint64_t)run_buffer; }
void arena_free(uint64_t address, uint64_t count) { (void)count; assert(address == (uint64_t)run_buffer); }
static unsigned completed;
void disk_writeback_complete(bool all, bool wrote) { assert(all && wrote); completed++; }
bool disk_inode_live(const fat32_file_t* file) { return memory_file_disk_find(file) != NULL; }
int task_wait_channel_killable_until(void* channel, uint64_t deadline) { (void)channel; (void)deadline; abort(); }   /* daemon_*, as above */
uint64_t task_daemon_patience(void) { abort(); }
uint64_t task_set_daemon_patience(uint64_t ns) { (void)ns; abort(); }
bool mount_daemon_silent(unsigned mount) { (void)mount; abort(); }
static unsigned closes, fail_dispose;   /* closes of other tasks that come in while a disposal waits; disposals that fail */
int fat32_dispose_file(fat32_file_t* file) {
    assert(file->detached); disposed++;
    if (closes) { closes--; disk_orphan_collect(); }
    if (fail_dispose) { fail_dispose--; return -1; }
    file->first = file->size = 0; return 0;
}
uint64_t page_alloc(void) {
    for (unsigned i = 0; i < 256; i++) if (!allocations[i].refs) {
        void* p = _aligned_malloc(4096, 4096); assert(p); memset(p, 0, 4096);
        allocations[i] = (struct allocation){(uint64_t)p, 1}; allocated++; return (uint64_t)p;
    }
    abort();
}
static struct allocation* allocation(uint64_t address) {
    for (unsigned i = 0; i < 256; i++) if (allocations[i].refs && allocations[i].address == address) return &allocations[i];
    abort();
}
void page_free(uint64_t address) { struct allocation* a = allocation(address); if (!--a->refs) { _aligned_free((void*)address); allocated--; } }
void page_retain(uint64_t address) { allocation(address)->refs++; }
uint32_t page_references(uint64_t address) { return allocation(address)->refs; }
bool accessible(uint64_t address, uint64_t size, bool write) { (void)size; (void)write; return address != 0; }
void panic(const char* message) { fprintf(stderr, "%s\n", message); abort(); }
uint64_t native_realtime_ns(void) { static uint64_t time; return time += 2000000000ULL; }
struct credentials* credentials_current(void) { return (void*)1; }
uint32_t credentials_kernel_id(struct credentials* c, bool group, unsigned which) { (void)c; (void)group; (void)which; return 1000; }
uint32_t credentials_visible_id(uint32_t id, bool group) { (void)group; return id; }
bool credentials_capable(struct credentials* c, struct user_namespace* ns, unsigned cap) { (void)c; (void)ns; (void)cap; return false; }
bool memory_file_writable_maps(struct memory_file* file) { return file->disk_backed; }
void memory_file_invalidate(struct memory_file* file, uint64_t size) { (void)file; (void)size; }
void memory_file_writeprotect_range(struct memory_file* file, uint64_t first, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) assert(*cache_slot(file, first + i) & DIRTY);
    protects += count;
}
void memory_file_refresh_views(struct memory_file* file) { file_refresh_views(&file->disk); }
int fat32_refresh_file(fat32_file_t* file) { *file = entry; return 0; }
int32_t fat32_read_file(fat32_file_t* file, uint64_t offset, uint64_t count, void* output) {
    *file = entry; if (offset >= entry.size) return 0;
    if (count > entry.size - offset) count = entry.size - offset;
    memcpy(output, bytes + offset, count); return count;
}
int fat32_write_file(fat32_file_t* file, uint64_t offset, uint64_t count, const void* data) {
    writes++; if (fail_write && writes == fail_write) return -1;
    assert(offset <= sizeof(bytes) && count <= sizeof(bytes) - offset);
    if (offset > entry.size) memset(bytes + entry.size, 0, offset - entry.size);
    memcpy(bytes + offset, data, count); if (offset + count > entry.size) entry.size = offset + count;
    *file = entry; return count;
}
int fat32_truncate_file(fat32_file_t* file, uint64_t size) {
    if (size > sizeof(bytes)) return -2;
    if (size > entry.size) { grows++; memset(bytes + entry.size, 0, size - entry.size); }
    entry.size = size; *file = entry; return 0;
}
int disk_file_stamp(fat32_file_t* file, uint64_t changed_ns) {
    if (fail_stamp) return -1;
    entry.mtime = changed_ns; *file = entry; return 0;
}
int64_t disk_mtime_ns(const fat32_file_t* file) { return file->mtime; }
bool disk_posix(void) { return false; }
uint64_t disk_file_max_size(const fat32_file_t* file) { (void)file; return sizeof(bytes); }
void file_refresh_views(const fat32_file_t* file) { disk_orphan_refresh(file); assert(file->size == entry.size); }
uint32_t fat32_time_to_unix(uint16_t date, uint16_t time) { (void)date; return time; }
void vga_print(const char* text) { (void)text; }
int kernel_io_wait(void* channel, uint64_t deadline, bool killable) { (void)channel; (void)deadline; (void)killable; abort(); }   /* files of a FUSE daemon only */
int main(void) {
    entry.dir_lba = 100; strcpy(entry.name, "cache.dat");
    struct memory_file* file = memory_file_disk_get(&entry); assert(file);
    memset(bytes, 0xC1, sizeof(bytes));
    uint8_t input[8192]; memset(input, 0x42, 4096); memset(input + 4096, 0x73, 4096);
    assert(memory_file_io(file, (uint64_t)input, sizeof(input), 0, true) == sizeof(input));
    assert(memory_file_dirty_total() == 2 && memory_file_dirty_files() == 1);
    fail_write = 2;
    assert(memory_file_sync(file, 0, ~0ULL) == -5 && bytes[0] == 0x42 && entry.size == 4096 && !grows);
    assert(writes == 2 && protects == 2 && memory_file_dirty_total() == 2);
    memory_file_release(file); assert(memory_file_disk_find(&entry) && memory_file_disk_pages() == allocated);
    file = memory_file_disk_get(&entry); uint8_t result[8192];
    assert(memory_file_io(file, (uint64_t)result, sizeof(result), 0, false) == sizeof(result) && !memcmp(input, result, sizeof(result)));
    fail_write = 0; writes = 0; fail_stamp = true;
    assert(memory_file_sync(file, 0, ~0ULL) == -5 && !memcmp(bytes, input, sizeof(input)));
    assert(writes == 2 && protects == 4 && !memory_file_dirty_total() && memory_file_dirty_files() == 1);
    fail_stamp = false;
    assert(memory_file_sync(file, 0, ~0ULL) == 0 && !memcmp(bytes, input, sizeof(input)) && protects == 4);
    assert(entry.mtime == (int64_t)file->changed && !memory_file_dirty_files() && writes == 2);
    assert(!grows); /* Appends write data directly, without a duplicate zero-extension pass. */
    assert(memory_file_truncate(file, 17) == 0 && memory_file_truncate(file, 8192) == 0);
    assert(memory_file_sync(file, 0, ~0ULL) == 0);
    for (unsigned i = 0; i < 8192; i++) assert(bytes[i] == (i < 17 ? 0x42 : 0));
    memory_file_release(file); assert(allocated == 0 && memory_file_disk_pages() == 0);
    entry.size = 0; memset(bytes, 0xC1, sizeof(bytes)); file = memory_file_disk_get(&entry);
    assert(memory_file_io(file, (uint64_t)"A", 1, 0, true) == 1);
    assert(memory_file_io(file, (uint64_t)"Z", 1, 12288, true) == 1);
    assert(memory_file_sync(file, 0, 4096) == 0 && entry.size == 12289 && bytes[0] == 'A');
    for (unsigned i = 1; i < 12289; i++) assert(bytes[i] == 0);
    uint8_t deferred; assert(memory_file_io(file, (uint64_t)&deferred, 1, 12288, false) == 1 && deferred == 'Z');
    assert(memory_file_sync(file, 0, ~0ULL) == 0 && bytes[12288] == 'Z');
    memory_file_release(file); assert(!allocated && !memory_file_disk_pages());
    puts("PASS cache retries partial data/metadata failures without losing dirty bytes; shrink/regrow and ownership cleanup");
    /* Enable the boot-time contiguous buffer after exercising the per-page fallback. */
    memory_file_writeback_init();
    entry.size = 0; entry.mount = 7;
    file = memory_file_disk_get(&entry);
    assert(memory_file_io(file, (uint64_t)input, 1, 1ULL << 32, true) == -27);
    assert(memory_file_truncate(file, 1ULL << 32) == -27);
    assert(memory_file_io(file, (uint64_t)input, sizeof(input), 0, true) == sizeof(input));
    memory_file_forget_mount(7); assert(memory_file_disk_find(&entry) == file);
    memory_file_release(file); writes = 0; fail_write = 1;
    assert(memory_file_writeback(true, 0, 0) == 1 && writes == 1 && completed == 1);
    assert(memory_file_dirty_total() == 2 && memory_file_dirty_files() == 1);
    memory_file_forget_mount(8); assert(memory_file_disk_find(&entry) == file);
    fail_write = 0;
    assert(!memory_file_writeback(true, 0, 0) && writes == 2 && completed == 2);
    assert(entry.size == sizeof(input) && !memcmp(bytes, input, sizeof(input)));
    assert(!allocated && !memory_file_disk_pages() && !memory_file_dirty_total() && !memory_file_dirty_files());
    puts("PASS batched writeback retries, mount isolation, 64-bit size guards and dirty accounting");
    for (unsigned i = 1; i <= 700; i++) {
        fat32_file_t source = {.dir_lba = 100 + i}, moved = {.dir_lba = 2000 + i};
        source.native_ino = disk_inode_id(&source);
        assert(disk_inode_reserve(2) == 0); disk_inode_rekey(&source, &moved);
        fat32_file_t reused = {.dir_lba = source.dir_lba};
        assert(disk_same_inode(&source, &moved) && !disk_same_inode(&source, &reused));
        assert(disk_inode_reserve(1) == 0); disk_inode_rekey(&moved, NULL);
        reused.dir_lba = moved.dir_lba; assert(!disk_same_inode(&moved, &reused));
    }
    memset(&entry, 0, sizeof(entry)); entry.dir_lba = 1000000;
    fat32_file_t old = entry; old.native_ino = disk_inode_id(&old);
    struct memory_file* original = memory_file_disk_get(&old); assert(original);
    assert(memory_file_io(original, (uint64_t)input, sizeof(input), 0, true) == sizeof(input));
    assert(memory_file_dirty_total() == 2 && !memory_file_pinned_pages());
    struct disk_orphan* orphan = disk_orphan_prepare(); assert(orphan);
    fat32_file_t removed = old; removed.detached = true;
    disk_orphan_adopt(orphan, &removed); memory_file_disk_moved(&old, &removed);
    assert(disk_inode_reserve(1) == 0); disk_inode_rekey(&old, NULL);
    struct memory_file* replacement = memory_file_disk_get(&entry); assert(replacement && replacement != original);
    assert(!memory_file_dirty_total() && memory_file_pinned_pages() == 2);
    assert(!memory_file_reclaim(16));
    memset(result, 0, sizeof(result));
    assert(memory_file_io(original, (uint64_t)result, sizeof(result), 0, false) == sizeof(result));
    assert(!memcmp(input, result, sizeof(result)));
    assert(!memory_file_io(replacement, (uint64_t)result, sizeof(result), 0, false));
    disk_orphan_collect(); assert(disposed == 0);
    memory_file_release(original); disk_orphan_collect(); assert(disposed == 1 && memory_file_disk_find(&entry) == replacement);
    assert(!memory_file_pinned_pages());
    memory_file_release(replacement); assert(allocated == disk_inode_pages() && memory_file_disk_pages() == 0);
    puts("PASS stable inode identities across 700 moves/unlinks, slot reuse, orphan data survives reclaim and last-reference reclamation");
    /* The disposal of an unlinked file waits (a FUSE daemon's RELEASE), and other tasks close files meanwhile. */
    unsigned pages = allocated; disposed = 0;
    for (unsigned i = 0; i < 3; i++) {
        fat32_file_t gone = {.dir_lba = 3000000 + i, .native_ino = 0x7000000000000000ULL + i, .detached = true};
        orphan = disk_orphan_prepare(); assert(orphan); disk_orphan_adopt(orphan, &gone);
    }
    closes = 2; disk_orphan_collect();
    assert(disposed == 3 && allocated == pages && !orphans);
    fat32_file_t gone = {.dir_lba = 3000003, .native_ino = 0x7000000000000003ULL, .detached = true};
    orphan = disk_orphan_prepare(); assert(orphan); disk_orphan_adopt(orphan, &gone);
    fail_dispose = 1; disk_orphan_collect(); assert(disposed == 4 && orphans == orphan);
    disk_orphan_collect(); assert(disposed == 5 && allocated == pages && !orphans);
    puts("PASS unlinked files are given back once while other closes come in, and again after a failure");
}
