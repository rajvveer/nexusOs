# Desktop recovery

Use the host terminal at the root of a NexusOS checkout with Python 3.10 or newer. Shut the guest down cleanly, close the VM and leave both input images offline until the command finishes. On Windows the tool denies writers while it reads an image. On POSIX, locks are advisory.

Choose private storage for the repository and the output. **Restore points are unencrypted full disk images** and can contain passwords, browser sessions, other users' files and deleted data. Keep an independent copy on a separate device. See [Backup and restore](BACKUP.md) for repository verification and copying.

These commands operate on trusted raw NexusOS desktop images with an ext4 or FAT32 filesystem and a `/home/nexus` directory. The filesystem reader must support the image layout. Encrypted roots and VM snapshot formats such as qcow2 are unsupported. Neither input image is edited. Each output must be a new filename outside the repository, in an existing directory. Allow space for the repository and one full working image. Use a local filesystem that supports hard links on POSIX.

## Before an update or upgrade

Substitute your stopped image for `current.img`. Save a restore point and prepare a separate image for the update in one command.

```text
python -I arch/x86_64/nexus_recovery.py point --source current.img --repo history --output upgrade.img
```

Record the printed restore point ID. Point the VM at `upgrade.img`, apply the update there, and confirm the desktop and files work. Keep `current.img` offline. To create only the restore point, omit `--output upgrade.img`. The [backup tool](BACKUP.md) reuses unchanged blocks and may return the previous ID for an identical image.

## Require a restore point for System Upgrade

System Upgrade converts a FAT32 desktop to ext4 between sessions. Normally it keeps the original as a sibling named `*-fat.img` until you choose to keep the new system or run `finish`. To retain a separate, verified copy after that, set **NEXUS_RESTORE_REPO** in the host process before starting the desktop launcher. Use an absolute path to a dedicated, private repository with enough free space. For example, in PowerShell, set the variable before starting the launcher from that same terminal.

```powershell
$env:NEXUS_RESTORE_REPO = 'D:\NexusHistory'
```

Choose System Upgrade in Settings and shut down cleanly. Leave the variable set for every launcher invocation until the conversion succeeds. The same option works for a direct offline conversion of a chosen copy.

```powershell
python -I arch/x86_64/migrate_disk.py run --disk upgrade.img
python -I arch/x86_64/migrate_disk.py status --disk upgrade.img
```

The upgrade saves and verifies a complete restore point under the upgrade lock before conversion. The terminal prints the ID and a successful upgrade records it in the host status file. If the restore point fails or leaves insufficient space, the upgrade stops and the original request remains pending. The launcher can still start the old installation. Correct the problem before retrying. This option cannot honor `--skip` because the backup includes the entire image.

Unset the variable with `Remove-Item Env:NEXUS_RESTORE_REPO` when finished. Leaving it unset keeps the launcher's usual sibling-only behavior. The option applies to `migrate_disk.py run` and System Upgrade in the launcher. For routine package updates or standalone conversions through `sysinstall.py`, create a point manually.

## Roll back

List the saved IDs and replace `POINT_ID` below with the complete ID you want to recover.

```text
python -I arch/x86_64/nexus_backup.py list --repo history
python -I arch/x86_64/nexus_recovery.py rollback --repo history --snapshot POINT_ID --output recovered.img
```

Rollback reconstructs the entire disk as of that point. It verifies each block, including zero-filled ranges, reads the new image back and checks its filesystem before making the output visible. Select `recovered.img` in the VM with the previous disk detached. Keep the previous disk for any newer work. These commands leave the VM configuration unchanged.

**A point taken after an upgrade request in Settings includes the pending request.** The launcher may otherwise attempt the upgrade again. To start the old system without repeating that request, use the following command instead. It verifies the complete image, removes the pending FAT32 upgrade request only on the new copy, then checks the edited filesystem. It refuses images without a pending FAT32 upgrade. The saved point remains byte-for-byte intact.

```text
python -I arch/x86_64/nexus_recovery.py rollback --repo D:\NexusHistory --snapshot POINT_ID --output previous.img --cancel-upgrade
```

## Factory reset

Supply a separate, known-clean, compatible installation as `factory.img`. The tool checks the filesystem but cannot prove the origin of a base image or that it will boot. Choose a base you trust with the expected desktop account, OS version and disk layout. A clean reset gives you a verified copy of that installation, including any account settings and files already on it.

```text
python -I arch/x86_64/nexus_recovery.py reset --source current.img --pristine factory.img --repo history --output fresh.img
```

To bring personal files into the new installation, use this command instead.

```text
python -I arch/x86_64/nexus_recovery.py reset --source current.img --pristine factory.img --repo history --output fresh-with-files.img --keep-personal-files
```

Both forms save and verify a whole-disk restore point of `current.img` before publishing the reset disk. Record the ID so you can roll back. The reset leaves the source and history intact. It does not securely erase data.

The keep option copies regular files, subfolders and empty directories under **Desktop, Documents, Downloads, Music, Pictures and Videos** in `/home/nexus`. Missing folders are skipped. Settings elsewhere, installed apps, credentials outside those folders and other accounts stay in the original image and restore point. Files inside the selected folders are copied regardless of whether they are hidden or sensitive.

On ext4, new files and directories belong to the owner of the pristine home directory with modes 0600 and 0700 respectively. Original permissions, ACLs, timestamps and hard-link relationships are not retained. FAT32 uses its native naming and permissions. Copied files are read back and compared by SHA-256. An unsupported link or special file, a nonportable name, a file over 64 MiB, a conflicting file in the pristine image or insufficient space stops the operation. Use a whole-image rollback to retain exact contents and metadata.

## If a check fails

Leave the original images and repository intact. A failed operation may have saved a verified point before stopping. Check the list above. Close open writers, check free space, and choose a new output name. If an image has a pending journal or filesystem errors, work from an independent, clean copy. The recovery tool never repairs an input. For a damaged backup, verify an independent repository. Do a separate boot check before relying on a recovered system.

Fixture-only host checks run with `python -I tests/test_nexus_recovery.py`, `python -I tests/test_upgrade_restore_point.py` and `python -I tests/test_nexus_backup.py`.
