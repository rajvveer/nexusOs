# Nexus Home and persistent desktops

Use an independent workspace for a desktop that remembers your files between boots. Each workspace has its own boot image and writable disk. A workspace in this guide is a virtual machine. The four virtual desktops inside Aurora are separate.

For a clean coding lab with private copies, checkpoints and shareable lessons, see [Nexus Fork](NEXUS_FORK.md). Launch it with `build.bat fork` after preparing the lab runtime. It never imports your installed desktop.

## First launch

On Windows, shut down the desktop VM. In a checkout with Python 3.11+, QEMU, the prepared desktop SDK, the pinned build tools and a FAT32 desktop image, run these commands from the repository root.

```bat
build.bat x64 build
build.bat workspace start daily --build --rar
```

The first command rebuilds the x64 kernel in the normal build directory. The second builds Aurora, stages its executables in a temporary overlay, then copies the result into a new workspace. It starts Nexus Home after checking the new disk. Allow room for a full copy of the source disk plus future changes. Keep the original VM stopped during the copy. The default source is `arch/x86_64/out/desktop64.img`. Use `--disk PATH` to select another stopped raw FAT32 desktop. Only use trusted images. The copy includes **all data from the original disk**, including accounts, private files, browser sessions and potentially deleted data. Keep it private.

`--rar` includes the [RAR runtime](RAR.md) and may fetch pinned packages if absent from the host cache. It is independent of guest networking. Omit it for a build without those packages. Use `create` in place of `start` to prepare a new workspace without booting it. For a prepared build, `--runtime DIR` takes the place of `--build`. The directory must contain `nexus64.img`, `desktop.elf`, `aurora_app.elf` and `sha256.json` mapping each filename to its SHA-256 hex digest. Checksums detect changes to the supplied files. Use a trusted source for the directory and its manifest.

## Everyday use

```bat
build.bat workspace run daily
build.bat workspace run daily --network
build.bat workspace list
```

Networking is off by default. For accelerated graphics use `--graphics virgl` or `--graphics venus` with an appropriate [QEMU setup](GAMES.md). Add `--games` to attach your existing writable games disk. Its contents are shared across sessions and **excluded from workspace recovery**. The default omits that disk. You can set `--cpus 1` through `--cpus 4` and `--memory 1024` through `--memory 16384` in MiB. For paired Docker use the [companion launcher](NATIVE_TOOLS.md). Shut down from the guest menu and wait for QEMU to exit. Closing the VM abruptly can lose writes.

`start` reopens an existing workspace and ignores creation options. It never upgrades its kernel or replaces files with a new build. To try a newer build, choose a new workspace name and transfer important documents separately. [Desktop preview](DESKTOP_PREVIEW.md) provides a temporary session.

Use `--size-gib 16` at creation to give the new desktop at least 16 GiB of virtual capacity. The importer grows only an independent copy in the standard single-partition FAT32 layout. Existing larger sources retain their size. During creation, allow room for both an expanded sparse temporary file and the final qcow2 image. The host needs more space as you fill the guest disk. This option leaves existing workspaces unchanged.

At creation, use `--cloud` for [provider and phone transfers](CLOUD.md) and `--rootfs busybox` for a [native Linux example](NATIVE_TOOLS.md). These options may download checksum-pinned files on the host. In a new workspace you can combine them with `--rar`.

## Inside Nexus Home

Click a card or use Tab or arrow keys and Enter. Number keys 1 through 8 open Files, Notes, Photos, an interactive shell, Activity Monitor, Network, Settings and Desktop Help. Press ? for another tip. CPU and memory readings come from the guest. Storage measures the filesystem containing your home directory. Click a gauge to open Activity Monitor. Reopen Nexus Home from Launchpad or Ctrl+Space.

When the usual app search finds no name, Spotlight compares character pairs against short examples locally. Try **ram kitni hai**, **pair bluetooth**, **app store** or **view images**. It suggests registered applications only. Press Enter to launch a suggestion.

## Recovery

Run these commands with the workspace shut down.

```bat
build.bat workspace check daily
build.bat workspace checkpoint daily before-update
build.bat workspace status daily
build.bat workspace restore daily before-update recovered
build.bat workspace run recovered
```

Each launch saves a pre-boot disk checkpoint. Up to three automatic checkpoints are retained. After an interrupted launch, `status` reports a protected recovery point. The launcher checks disk metadata before a retry and retains that first point across repeated failures. An unconfirmed shutdown can also result from a launcher crash. Nothing rolls back automatically. To copy the protected state to a new workspace before another successful session, run `build.bat workspace recover daily rescue`. After a confirmed clean shutdown the marker clears and normal checkpoint rotation resumes. Named checkpoints remain until you remove the workspace. Use a name containing letters and avoid the reserved `boot-` prefix. `status` lists all checkpoint names. `restore` creates a new independent workspace and refuses an existing destination. The source stays intact. Each restore needs room for another disk. No running RAM state is saved.

Workspace directories live under `NEXUS_DATA/workspaces`, normally `arch/x86_64/out/data/workspaces`. Keep that directory when cleaning build products. A session lock prevents concurrent management. `check` verifies the pinned kernel digest, virtual capacity and qcow2 metadata. It cannot validate every guest file or recover from lost storage. Checkpoints share the same qcow2 file, so keep separate [backups](BACKUP.md) of important data. Back up the complete workspace directory only while the VM is stopped.

## Verification

```bat
python -I tests/test_nexus_workspace.py
python -I tests/test_nexus_workspace_boot.py --disk PATH_TO_DISPOSABLE_DESKTOP_COPY.img
```

The first test uses small generated disks, qemu-img and qemu-io. The second requires room for two full desktop copies and a guest with Bash and grep. It exercises all Home shortcuts, Files history, editing, undo, redo, saving, discarding unsaved changes, clean shutdown, persistence and independent recovery over four offline boots. Add `--tools` to exercise the native BusyBox program, cloud help and Spotlight suggestions. Pass `--screenshot PATH.png` to capture Home with Pillow. Use only disposable copies. The test replaces the note inside its temporary workspace.
