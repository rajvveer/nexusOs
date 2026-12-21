#ifndef NEXUS_X86_64_RUST_CORE_H
#define NEXUS_X86_64_RUST_CORE_H

#include "../../kernel/types.h"

/* Scalar scheduling policy only. C owns the runqueue and CPU state. */
uint64_t nexus_sched_vruntime(uint64_t base, uint64_t elapsed, int32_t nice, uint32_t policy, uint32_t pid);
uint32_t nexus_sched_prefer(uint32_t candidate, uint32_t selected, uint32_t cursor);
#endif
