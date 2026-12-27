/* Path buffers for PATH_MAX (abi3b, wave 3b). Path names may be as long as Linux's PATH_MAX, 4096 bytes with the NUL
 * (FAT32_PATH_MAX on the 64-bit kernel), at system call entry, in the VFS walk, in mount routing and in /proc. A buffer
 * of that size on the kernel stack in every function of a walk would overflow the 64 KiB task stack, so the path
 * buffers of the kernel are pages: KPATH(name, failure) (native.h) declares `char* name` holding one, released when the
 * name goes out of scope (__attribute__((cleanup)): every return path and break releases it). Without memory the
 * function returns `failure` (a system call: ENOMEM); KPATH_TRY leaves the check to the function.
 *
 * The pages come from a pool filled once at boot (kpath_init, before the boot self-tests take their page baselines):
 * an allocation pops one (a spinlock, no page-allocator work), a release pushes it back while the pool is below its
 * size and frees it otherwise; more buffers than the pool holds at once come from the page allocator and go back to
 * it, so the number of pages in use is the same before and after any sequence of balanced calls. The debug kernel
 * (NEXUS_DEBUG_KERNEL) always uses the page allocator, so memdebug's poison catches a use after release.
 *
 * kstr: an immutable reference-counted string (a mapping's file name for /proc/PID/maps: a split or a fork's copy of a
 * mapping takes a reference instead of a copy). Reference counts are atomic: copies may live in several address spaces. */
#include "native.h"
#include "../../kernel/string.h"

#define KPATH_POOL 256U
#define KPATH_BYTES 4096ULL   /* one page */
_Static_assert(FAT32_PATH_MAX <= KPATH_BYTES, "path buffer size");
static uint64_t pool[KPATH_POOL];
static unsigned pool_count, pool_size;
static volatile int pool_lock __attribute__((unused));   /* (the debug kernel bypasses the pool: memdebug sees every buffer) */
static uint64_t pool_misses;   /* allocations the pool could not serve (statistics) */

void kpath_init(void) {
    while (pool_size < KPATH_POOL) {
        uint64_t page = arena_alloc(KPATH_BYTES); if (!page) break;
        pool[pool_count++] = page; pool_size++;
    }
}
char* kpath_alloc(void) {
    uint64_t page = 0;
#ifndef NEXUS_DEBUG_KERNEL
    spin_acquire(&pool_lock);
    if (pool_count) page = pool[--pool_count]; else pool_misses++;
    spin_release(&pool_lock);
#endif
    if (!page) page = arena_alloc(KPATH_BYTES);
    if (!page) return NULL;                                   /* the pool and the page allocator are both exhausted */
    *(char*)page = 0; ((char*)page)[KPATH_BYTES - 1] = 0;   /* (strncpy(buffer, s, FAT32_PATH_MAX - 1) stays terminated) */
    return (char*)page;
}
void kpath_free(char* buffer) {
    if (!buffer) return;
    uint64_t page = (uint64_t)buffer;
#ifndef NEXUS_DEBUG_KERNEL
    spin_acquire(&pool_lock);
    if (pool_count < pool_size) { pool[pool_count++] = page; page = 0; }
    spin_release(&pool_lock);
#endif
    if (page) arena_free(page, KPATH_BYTES);
}
void kpath_cleanup(char** buffer) { kpath_free(*buffer); *buffer = NULL; }
uint64_t kpath_pool_misses(void) { return pool_misses; }

struct kstr { uint32_t references, size; char text[]; };
struct kstr* kstr_new(const char* text) {
    if (!text || !text[0]) return NULL;   /* NULL is the empty string */
    uint32_t length = (uint32_t)strlen(text), size = (uint32_t)sizeof(struct kstr) + length + 1;
    struct kstr* s = kalloc(size); if (!s) return NULL;
    s->references = 1; s->size = size; memcpy(s->text, text, length + 1);
    return s;
}
struct kstr* kstr_get(struct kstr* s) { if (s) __atomic_add_fetch(&s->references, 1, __ATOMIC_RELAXED); return s; }
void kstr_put(struct kstr* s) { if (s && !__atomic_sub_fetch(&s->references, 1, __ATOMIC_ACQ_REL)) kfree(s, s->size); }
const char* kstr_text(const struct kstr* s) { return s ? s->text : ""; }
