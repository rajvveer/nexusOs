# Aurora desktop preview

Shut down the desktop VM first. From the repository root on Windows run

```bat
build.bat preview --build --open home
```

This rebuilds Aurora in the normal build directory. The launcher stages the new compositor and apps on a temporary qcow2 overlay of the stopped FAT32 desktop image. **All guest changes disappear when the VM exits.** The guest can still read files from the base disk. Use a separate test disk and trusted files. Network access is off unless explicitly enabled. The preview skips the games disk, automatic upgrades and publication. The regular launcher continues using the installed desktop.

A prepared desktop SDK, Zig, Python, QEMU, qemu-img and the built kernel are required. Use `build.bat x64 build` to rebuild the kernel separately with the VM stopped. The preview uses the current kernel image. Use `--disk PATH` to choose another raw FAT32 desktop. The preview does not stage ext4 desktops.

See [cloud and phone transfers](CLOUD.md), [native Linux programs and Docker storage](NATIVE_TOOLS.md) and [Docker and WebDAV](DESKTOP_SERVICES.md) for paired container sessions and native cloud transfers. Use `--rar` to stage the [archive runtime](RAR.md). See [multitouch](AURORA_GESTURES.md) for supported USB report formats and gestures.

For persistent files and pre-boot recovery, use [Nexus Home workspaces](WORKSPACES.md). You can also start a temporary session with `--open notes` or `--open photos`.

## Try a project

```bat
build.bat preview --open monitor
build.bat preview --open photos --project C:\Pictures\demo
build.bat preview --open shell --project C:\Projects\demo --memory 3072 --cpus 4
build.bat preview --project C:\Downloads\demo.exe --graphics venus
build.bat preview --check --project C:\Projects\demo
```

The launcher copies a file into a temporary folder and opens Files. For a directory it starts a shell there. It never runs the imported program automatically. Keep the source idle during staging. Only include files you intend to share. The directory importer skips dotfiles, common dependency folders and several key file types. It rejects links and limits projects to 64 MiB, 2,048 entries and 16 levels. Empty directories are omitted. Files never sync back to the host. Use `--check` to stage and verify the overlay without booting.

Graphics options are `cpu` (default), `virgl` and `venus`. Venus requires a configured QEMU build as in [Games](GAMES.md). Windows graphics requires the guest's Wine, Mesa and DXVK setup. Add `--network` for user-mode networking. A preview does not provide a security boundary for hostile programs.

## Daily controls

| Task | How |
| --- | --- |
| Navigate | Ctrl+L opens a folder by path, with Tab to complete it. Use ~ for home. Alt+Left and Alt+Right move through the visited folders. Backspace or Alt+Up goes up. Alt+Home opens home. |
| Write notes | Notes keeps a notebook in Documents/Notes and saves by itself. Ctrl+N starts a note. Ctrl+Shift+F searches all notes. A text file opened from Files is edited in place and saved with Ctrl+S. |
| Find in Notes | Ctrl+F finds, Ctrl+H replaces. Enter goes to the next match. Esc closes the search. |
| Undo | Ctrl+Z undoes in Notes, Paint and Files. Ctrl+Y or Ctrl+Shift+Z redoes in Notes and Paint. |
| View images | Open a PNG, JPEG or BMP in [Photos](PHOTOS.md). Use R to rotate, the wheel to zoom and F to fit. |
| Open Terminal | Ctrl+Alt+T. Ctrl+Shift+T opens a tab, Ctrl+Shift+F searches the output. |
| Inspect processes | Ctrl+Space, search for Activity Monitor and press Enter. Filter by name or PID, sort from the headings, pause or refresh. CPU usage covers all cores. |
| Move between workspaces | Hold Super while scrolling, or use Super+1 through Super+4. Super+W opens the overview. |
| Manage files | Ctrl+N creates a folder. F2 renames. Ctrl+C, Ctrl+X and Ctrl+V copy and move, dragging onto a folder moves (with Ctrl: copies). Space shows the details. Ctrl+Z undoes the last change. |
| Recover a file | Delete moves to the Trash. Ctrl+B opens it, a right click on an item puts it back. Existing names are preserved. |
| Search | Ctrl+F searches names. Ctrl+G searches text in the files of the folder. Esc clears. |
| Extract | Ctrl+E or open a ZIP or RAR archive. Stored and DEFLATE ZIP are supported with zlib. RAR requires libarchive.so.13. Extraction requires a new destination, with limits of 4,096 entries and 512 MiB. |
| Inspect or launch | Info shows type, size and mode. Opening a detected executable x86-64 ELF with execute permission prepares its path in Terminal. Review and press Enter to run, or Esc to cancel. For detected x86-64 type 2 AppImages, Files proposes [extract-and-run](https://docs.appimage.org/user-guide/troubleshooting/fuse.html) in Terminal. This depends on the bundled runtime and enough guest temporary space. Mach-O detection reports an unsupported macOS program. Header detection cannot establish binary compatibility. |

The terminal uses Bash or sh if installed. In the native runner, `isolate PROGRAM [ARGS]` creates user, network and System V IPC namespaces for a non-root command, maps the caller's IDs and drops capabilities. In Bash use `/bin/aurora-app isolate PROGRAM [ARGS]`. The network namespace is loopback-only. Filesystems, process IDs, local sockets, environment and inherited descriptors are shared. This is for trusted development tools. Use the paired Docker VM for container images.

## Recovery and hardware

`build.bat backup --help` lists backup commands. [Backup and restore](BACKUP.md) covers version history, verification, restore, scheduled scans and one-way replication to a local sync folder. Backups are unencrypted. No job or cloud account is configured by the build.

GPU diagnostics identify the GeForce RTX 5070 (10de:2f04) and AMD Radeon integrated graphics (1002:13c0). Native output remains firmware framebuffer only. QEMU uses virtio-gpu. [RZ616 firmware](MT7922_FIRMWARE.md) covers MT7922 Wi-Fi command framing and the USB Bluetooth firmware loader. The [experimental station](RZ616_PCIE.md) adds polled PCIe queues and radio commands. [GPU firmware and copy commands](NATIVE_GPU.md) have offline tests. Physical connectivity and vendor acceleration remain open.

## Regression tests

`test_aurora_apps.py` opens every built-in application, takes a screenshot of it, gives it random input and closes it.

```bat
python -I tests/test_nexus_preview.py
python -I tests/test_nexus_preview.py --disk PATH_TO_DISPOSABLE_DESKTOP_COPY.img
python -I tests/test_aurora_apps.py --disk PATH_TO_DISPOSABLE_DESKTOP_COPY.img
python -I tests/test_aurora_models.py
python -I tests/test_aurora_archive.py
python -I tests/test_aurora_notes.py
python -I tests/test_aurora_files_history.py
python -I tests/test_aurora_photos.py
python -I tests/test_nexus_backup.py
python -I tests/test_mt7922fw.py
```

The desktop smoke test needs the current built Aurora and a disposable copy with Bash, cat and grep. It uses a temporary overlay, disabled networking and a local QMP socket. The archive and namespace tests build small fresh FAT32 and ext4 fixtures. Neither test publishes an image.
