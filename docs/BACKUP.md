# Back up and restore NexusOS

For an offline system restore point, a separate disk to update, or a factory reset with personal files, see [Desktop recovery](RECOVERY.md).

Run the host tool from the checkout with Python 3.10 or newer. Each repository holds one source's history. Choose a private location outside the source, ideally on a separate disk. Backups are **unencrypted**. A raw image can include logins, deleted data and every account.

## Choose a source

Shut down NexusOS cleanly and close the VM before using an image. These examples use a spare image called `desktop-copy.img`. Replace it with your chosen image path. To back up only regular files and folders under `/home/nexus/Documents` on a NexusOS FAT32 or ext4 image, use

```text
python -I arch/x86_64/nexus_backup.py create --source desktop-copy.img --documents --repo backups/documents
```

Documents mode uses the repository's read-only guest filesystem readers. Use it on trusted images. It refuses links, a pending ext4 journal, missing Documents folders and individual files over 64 MiB. Use the whole-image option for larger files, other accounts, unsupported filesystems or exact guest metadata.

```text
python -I arch/x86_64/nexus_backup.py create --source desktop-copy.img --repo backups/disk
python -I arch/x86_64/nexus_backup.py create --source my-folder --repo backups/host
```

A single input file keeps its filename. Folder backups capture the contents, including empty folders. They preserve bytes and relative names, omit permissions, timestamps and ACLs, and reject symbolic links, special files and nonportable names. Use separate repositories for separate sources.

## Schedule and copy backups

```text
python -I arch/x86_64/nexus_backup.py watch --source desktop-copy.img --documents --repo backups/documents --interval 3600
python -I arch/x86_64/nexus_backup.py sync --repo backups/documents --cloud MySyncFolder/NexusDocuments
```

`watch` runs immediately, then waits the specified seconds after each scan. It reports failures and retries on the next cycle. Press Ctrl+C to stop. For unattended runs, schedule `create` with absolute paths in Task Scheduler or cron. The tool installs no background service. Windows denies concurrent writer handles during reads. POSIX locking is advisory. The tool also checks for source changes during each scan. These checks cannot guarantee a consistent live VM snapshot. Keep the VM closed during image backups.

`--cloud` is opt-in. Give it a dedicated local directory managed by your existing sync application. It also works on `create` and `watch`. The tool copies verified snapshots and missing objects one way, without deleting old versions. It makes no provider API calls. Your sync application handles uploads and may start immediately. Use a private destination you trust. Wait for synchronization to finish and download all files locally before recovery on another computer. Supply that directory as `--repo` for verification or restore.

## Check and recover

```text
python -I arch/x86_64/nexus_backup.py list --repo backups/documents
python -I arch/x86_64/nexus_backup.py verify --repo backups/documents
python -I arch/x86_64/nexus_backup.py restore --repo backups/documents --dest recovered
```

The list shows UTC snapshot IDs, file counts and logical sizes. Copy an ID after `--snapshot` to verify or restore one specific version. By default verification checks all versions and restore selects the latest. The destination must be new and outside the repository. Restore checks hashes while writing to a temporary folder and publishes only a completed result. Review recovered files before using them. A recovered disk remains a separate file until you explicitly choose to use it.

The tool scans the full source each time but stores only distinct nonzero 1 MiB blocks addressed by SHA-256. Consecutive identical snapshots reuse the same ID. There is no automatic retention limit. Never delete individual objects since many snapshots can share them. A failed scan can leave unused blocks. If a checksum fails, keep the damaged repository separate and verify an independent copy. Checksums detect corruption but do not authenticate a repository against malicious changes.

Run `python -I tests/test_nexus_backup.py` for fixture-only checks.
