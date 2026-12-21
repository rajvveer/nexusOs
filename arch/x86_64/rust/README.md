# x86-64 kernel Rust routines

Run `rustup target add x86_64-unknown-none` once for the active Rust toolchain.
The native build compiles `lib.rs` into one freestanding object for both kernel
links. The i386 build is unchanged.

Run the unit tests from the repository root with the host toolchain.

```sh
rustc --edition=2024 --test -Dwarnings arch/x86_64/rust/lib.rs -o kernel-tests
./kernel-tests
```

Keep the C declarations in [rust_core.h](../rust_core.h) in sync with the exports.
C owns the locks, object lifetimes and all kernel state updates. Rust receives
scalars or borrows a read-only buffer for one call. It must never keep a kernel
pointer after returning.

The kernel saves user FPU state separately. Use the soft-float target and
disable the red zone. The object links without a Rust runtime, so check
`llvm-nm -u arch/x86_64/out/kernel_rust.o` for unexpected dependencies after
changing the code or compiler. Check the final image against the BIOS size
limit and run `python -I tests/test_x64_kaslr.py` after a native build.
