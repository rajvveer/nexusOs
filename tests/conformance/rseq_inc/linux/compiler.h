/* Minimal stand-in for the kernel tree tools/include/linux/compiler.h (kabi3 rseq selftest build). */
#ifndef KABI3_LINUX_COMPILER_H
#define KABI3_LINUX_COMPILER_H
/* glibc >= 2.35 provides __rseq_offset/size/flags (ld.so): declare them instead of weak copies, which zig's link let interpose glibc's own */
#define __weak extern
#ifndef __always_inline
#define __always_inline inline __attribute__((always_inline))
#endif
#define __maybe_unused __attribute__((unused))
#define fallthrough __attribute__((__fallthrough__))
#endif
