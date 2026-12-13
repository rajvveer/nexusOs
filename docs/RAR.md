# Extract RAR archives in Aurora Files

Start `build.bat preview --build --rar` to stage the runtime for a temporary session. Open a `.rar` file and enter a **new folder name** in the extraction prompt. Press Enter. Files writes the contents beside the archive and preserves existing items. Use a different name if the destination already exists. In a disposable preview, extracted files disappear when you close the VM.

For **split RAR 4 and RAR 5 archives**, put all parts in one directory and open the first volume. Files recognizes numbered names such as `backup.part1.rar` and `backup.part01.rar`. Keep the same number padding, capitalization and base name across the set. Files checks the volume sequence before extraction. A missing, truncated or misordered part aborts the operation. Classic sets need the first-volume flag and a volume number in each end record. Older `.rar` plus `.r00` naming is unsupported.

The reader supports ordinary single-volume and numbered multi-volume archives through libarchive. It creates regular files and directories only. It refuses encrypted entries, links, duplicate files, absolute paths and parent traversal. Self-extracting executables, empty archives and unsupported compression modes are outside the supported set. Limits per archive are 64 volumes, 512 MiB of combined input, 512 MiB of extracted data, 4,096 entries and 32 path components. The worker extracts in a private staging directory, verifies lengths and checks classic RAR payload CRCs independently, then renames the finished tree without replacing an existing destination.

## Runtime

From the repository root, prefetch the guest libraries with

```text
python -I arch/x86_64/rar_runtime.py
```

The helper uses the existing unpacked `arch/x86_64/out/chrome-root` runtime. It fetches the amd64 packages for [libarchive](https://deb.debian.org/debian/pool/main/liba/libarchive/), [libacl](https://deb.debian.org/debian/pool/main/a/acl/), [liblz4](https://deb.debian.org/debian/pool/main/l/lz4/) and [libxxhash](https://deb.debian.org/debian/pool/main/x/xxhash/) from Debian. The four downloads total 474,048 bytes. Each package has an exact size and SHA-256 pin in `rar_runtime.py`. The helper extracts named libraries and copyright notices without executing package scripts. Its `files()` mapping supplies the same paths to preview staging and the guest test. The prefetch command alone does not modify a guest disk.

The default cache is `arch/x86_64/out/rar-runtime`. Set `NEXUS_RAR_CACHE` to use another local folder. If verification fails, move the named cache entry aside and rerun the helper. Fresh downloads require internet access on the host. A warmed cache supports offline runs.

## Reproduce the guest checks

With the x86_64 kernel, browser runtime, Zig and QEMU available, run

```text
python -I tests/test_aurora_archive.py
```

The test boots disposable FAT32 and ext4 fixtures with guest networking disabled. Each runs the Files backend as part of the native guest test. It verifies a generated RAR 4 archive with a nested file, an upstream Windows RAR archive, and all 1,200 decoded bytes from an upstream compressed RAR 5 sample. It also extracts a three-part classic RAR and checks the CRCs of both decoded files from an eight-part RAR 5 set. Negative tests cover starting on a later volume, missing and misordered parts, truncation and a flipped payload bit in a middle volume of each format. It checks existing destinations, duplicate names, traversal after a valid entry, a symbolic link, damaged checksums, a truncated stream, a malformed header and staging cleanup. Both guests must report the RAR, ZIP and backend success markers and exit cleanly.

The first test run also fetches fourteen SHA-256-pinned test inputs from [libarchive v3.8.1](https://github.com/libarchive/libarchive/tree/v3.8.1/libarchive/test). These are the [Windows archive](https://github.com/libarchive/libarchive/blob/v3.8.1/libarchive/test/test_read_format_rar_windows.rar.uu), [compressed RAR 5 archive](https://github.com/libarchive/libarchive/blob/v3.8.1/libarchive/test/test_read_format_rar5_compressed.rar.uu), [symlink archive](https://github.com/libarchive/libarchive/blob/v3.8.1/libarchive/test/test_read_format_rar5_symlink.rar.uu), [classic volumes](https://github.com/libarchive/libarchive/blob/v3.8.1/libarchive/test/test_rar_multivolume_single_file.part1.rar.uu) and [RAR 5 volumes](https://github.com/libarchive/libarchive/blob/v3.8.1/libarchive/test/test_read_format_rar5_multiarchive.part01.rar.uu). They stay in the host cache and temporary test images.
