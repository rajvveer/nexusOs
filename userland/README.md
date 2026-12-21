# NexusOS userland

These are the original i386 programs. From `NexusOS/` on Windows:

```powershell
.\build.bat apps
.\build.bat legacy
```

Log in as `root` / `root`. Spotlight (`Ctrl+Space`) launches Lua, Kilo, 2048,
Tetris and App Store. The GUI Terminal can run the same programs. `F12` opens
the kernel console, where `apps` lists installed programs.

```text
lua /disk/tests/check.lua
kilo /disk/notes.txt
sh
echo hello nexus | wc
echo saved > /disk/note.txt
cat /disk/note.txt
exit
```

Kilo: `Ctrl+S` saves, `Ctrl+Q` exits. Games: arrows/WASD, `q` exits; Tetris
also uses Space for a hard drop. `syscheck` runs the C runtime/process tests.
The shell provides quotes, pipes, `<`, `>`, `>>`, semicolons, `cd` and `exit`.
It does not implement expansion, scripting loops or job control. `grep` is a
literal substring filter. `cp`/`mv` refuse to overwrite an existing destination.

## Build

Install Rust 1.88 or newer and Cargo for the host tools. The `build-apps`
binary uses the vendored `tools/i686-elf` compiler. Its first Windows build
uses `uv` to install Meson 1.12.1 and Ninja 1.13.2 into `tools/userland-build`,
including Meson's isolated Python runtime. It uses `curl.exe` and `tar.exe` to
download and unpack checksum-pinned Picolibc 1.8.12. Subsequent builds reuse
the compiled library.

[Picolibc](https://github.com/picolibc/picolibc/tree/1.8.12) supplies the C library,
maths and stdio. `libc/src/platform.c` connects its POSIX hooks to NexusOS.
`libc/user.ld` places static i386 ELFs at `0x08048000`; the kernel provides
private pages, a 256 KiB user stack and a per-process heap. Library thread-local
storage is disabled because each process currently has one thread.

Lua 5.4.7 and Kilo C sources are vendored unchanged. They are compiled, and their
build scripts are not run. Picolibc's license collection is in
`licenses/Picolibc.txt`; Lua's notice is in `vendor/lua-5.4.7/doc/readme.html`
and Kilo's BSD notice is at the beginning of `vendor/kilo.c`.

## Rust host tools

Run these commands from the repository root. The executables in
`userland/native/target/release` run directly without Python or a shared
library for disk operations.

```sh
cargo build --release --locked --manifest-path userland/native/Cargo.toml
cargo test --release --locked --manifest-path userland/native/Cargo.toml
```

With the release directory on PATH you can create a **new** example image,
install a file, grow the image and inspect the result. Choose an unused output
path for `mkfat32` because it replaces the specified file.

```sh
mkfat32 example.img
fatput example.img mkdir tests put userland/tests/check.lua tests/check.lua
fatput example.img grow 64
fatput example.img ls tests
```

`fatput` also supports `rm` and `rmdir` for files and empty directories.
`grow --ensure` migrates a legacy image to 1 GiB and leaves an existing
expanded image alone. `gptwrap`, `mkuefi`, `mkiso` and `gen-kallsyms`
produce partitioned disks, EFI boot media, ISO images and kernel symbol
tables. `monitor qmon`, `monitor drive` and `monitor smoke` interact with
a running QEMU monitor on localhost.

`fatput` updates a temporary copy of the disk, checks the unchanged tail,
then replaces the original. It formats only an entirely empty FAT window and
rejects corrupt nonempty volumes. It supports legacy, MBR and GPT volumes.
Legacy and MBR writes preserve LBAs 20480..32767 (NPFS and RAM snapshots).
Long UTF-8 filenames are supported. Stop QEMU before installing into its disk image.

`build.bat apps` and `build.bat legacy` migrate legacy images to a 1 GiB disk while
preserving existing files. To grow it further, stop QEMU and run
`build.bat storage 8192` for an 8 GiB image. The current ATA driver addresses up to
128 GiB; FAT32 permits files up to 4 GiB minus one byte. Actual downloaded data
also needs sufficient free space on the host.

Browser downloads and `wget` stream to `/disk/Downloads`. Use Ctrl+S in the browser
to save a complete page/image even when its preview is limited. `wget URL
"/disk/Downloads/my file.zip"` chooses an explicit destination without overwriting
an existing file. Default filenames are made unique automatically.

Run the app build against a separate test disk from PowerShell.

```powershell
cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin build-apps -- C:\nexustest\mytest\disk.img
```

## Optional library for remaining Python callers

The Python checker, converter and migration scripts still import the filesystem
modules. Existing `fatput.main` and `fatput.edit` callers use Cargo to start
the same Rust installer. Only use `--in-place` on a private staging image.
It skips the temporary copy and cannot roll back a failed command.
Rust 1.88+ can accelerate ext4 directory hashes, allocation bitmap scans,
and metadata and journal CRC32C. The checksum code detects SSE4.2 on x86-64
and CRC on Arm64 at runtime, with a portable fallback. The FAT32 tools use
Rust to validate FAT copies, count free clusters, locate lost clusters and
walk chains. The Rust allocator checks space for the whole request before
linking the selected clusters in memory. Python handles all disk I/O and
repair decisions.
The shared library builds directly with rustc and requires no guest changes.

From the repository root in PowerShell, build and test a local copy.

```powershell
New-Item -ItemType Directory -Force out | Out-Null
rustc --edition=2024 --crate-type=cdylib -O userland/native/lib.rs -o out/fs_native.dll
$env:NEXUS_FS_NATIVE = (Resolve-Path out/fs_native.dll).Path
python -I userland/tests/test_native.py
```

On Linux or macOS, use the same steps in a shell.

```sh
mkdir -p out
rustc --edition=2024 --crate-type=cdylib -O userland/native/lib.rs -o out/fs_native.so
export NEXUS_FS_NATIVE="$PWD/out/fs_native.so"
python3 -I userland/tests/test_native.py
```

Only point the variable at a trusted library using its absolute path. An
explicitly configured library must load and pass the checksum self-test before
the tools can open an image. Rebuild the library after updating the native
sources or bindings. Unset the variable to return to Python.

## Tests

```powershell
python -I userland/tests/test_vm.py
```

The VM test boots image copies under `C:\nexustest\dailyuse_runtime`, exercises
math/stdio/malloc/setjmp, file I/O, invalid user pointers, pipes, spawn/wait,
close-on-exec and concurrent x87 state; runs Lua and game assertions; saves a
file in Kilo; and checks exact FAT file contents after shutdown. Screenshots
and serial logs remain in the work directory. `!EX:` or `!KR:` fails the test.

These are programs compiled for NexusOS, not general Linux/Windows/macOS binary
compatibility. There is no compiler running inside the guest yet.
