// Freestanding x86-64 kernel routines. Keep the C ABI in rust_core.h in sync.
#![cfg_attr(not(test), no_std)]
#![deny(unsafe_op_in_unsafe_fn)]

mod ext4;
mod pages;
mod scheduler;
