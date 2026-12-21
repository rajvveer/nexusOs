#ifndef NEXUS_X86_64_RUST_CORE_H
#define NEXUS_X86_64_RUST_CORE_H

#include "../../kernel/types.h"

/* Scalar scheduling policy only. C owns the runqueue and CPU state. */
uint64_t nexus_sched_vruntime(uint64_t base, uint64_t elapsed, int32_t nice, uint32_t policy, uint32_t pid);
uint32_t nexus_sched_prefer(uint32_t candidate, uint32_t selected, uint32_t cursor);

/* The caller holds pmm_lock and supplies one reference count per page.
 * Returns the first frame index of a suitable run, or UINT32_MAX. */
uint32_t nexus_find_frames(const uint32_t* refs, uint32_t pages, uint32_t reserved, uint32_t hint, uint32_t needed);

/* One pinned 4 KiB ext4 bitmap. On success returns a nonzero length and
 * writes the first bit to start. Only the start must precede start_limit. */
uint32_t nexus_ext4_find_run(const uint8_t* bitmap, uint32_t from, uint32_t start_limit,
                            uint32_t bits, uint32_t min_len, uint32_t want, uint32_t* start);
#endif
