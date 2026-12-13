# Cloud folders in NexusOS

The optional guest client supports scheduled sync and manual folder transfers through [rclone v1.76.1](https://github.com/rclone/rclone/releases/tag/v1.76.1). It includes Google Drive, OneDrive, Dropbox and WebDAV. The [single-file WebDAV client](DESKTOP_SERVICES.md#webdav) works independently.

## Launch

For a temporary desktop, run these commands in the Windows checkout with the [preview prerequisites](DESKTOP_PREVIEW.md).

```bat
build.bat x64 build
build.bat preview --build --cloud --network --open shell
```

The first use downloads a SHA-256 pinned Linux archive to `arch/x86_64/out/cloud-cache`. Set `NEXUS_CLOUD_CACHE` to use another directory. Only the guest runs the client. The package includes its documentation and license at `/usr/share/doc/rclone/README.txt`.

Preview changes disappear on shutdown. To keep the configuration, create a **new** [workspace](WORKSPACES.md) with `build.bat workspace start cloud-demo --build --cloud --network`. Reopen it with `build.bat workspace run cloud-demo --network`. Starting an existing workspace leaves its installed tools unchanged.

## Connect an account

1. In Open Shell, run `nexus-cloud config`. Choose `n` to add an account. Use a short name like `work` containing letters, numbers, hyphens or underscores.
2. At the storage prompt enter [drive](https://rclone.org/drive/) for Google Drive, [onedrive](https://rclone.org/onedrive/) for Microsoft OneDrive or [dropbox](https://rclone.org/dropbox/) for Dropbox. Review the requested scope and select the intended drive if prompted.
3. Complete the provider's browser authorization. If a browser cannot open in the guest, select the no-browser option and follow [rclone's remote setup instructions](https://rclone.org/remote_setup/) on a trusted machine. Paste the authorization result only into the interactive setup prompt.
4. Save the account, exit configuration and run `nexus-cloud accounts`. Use `nexus-cloud ls work:` to test access. For WebDAV, choose `webdav` and supply a trusted HTTPS endpoint.

The configuration can contain reusable tokens. Protect the guest disk, workspace copies and checkpoints. Consider setting a configuration password in the interactive wizard. Use `rclone config file` to locate the file. Removing a local account through `nexus-cloud config` does not revoke provider access. Revoke it separately in the provider's connected-app settings.

## Copy and compare

In Bash, replace the example paths with a dedicated folder and the account you configured. In Aurora's quick terminal, use `cloud` in place of `nexus-cloud`. Use Open Shell for prompts.

```sh
nexus-cloud ls work:
nexus-cloud upload ./Reports "work:Team reports" --dry-run
nexus-cloud upload ./Reports "work:Team reports"
nexus-cloud download ./Restored "work:Team reports"
nexus-cloud check ./Restored "work:Team reports"
```

The local directory comes first in both directions. Each [copy](https://rclone.org/commands/rclone_copy/) transfers the directory's contents recursively, skips existing filenames even if contents differ, and leaves destination-only files alone. These manual transfers run once. Avoid concurrent writers. On interruption, some files may already have transferred. `check` reads both sides and returns a nonzero status for differences or errors. It can consume download bandwidth. Restore into a new directory to examine conflicting versions.

The folder commands exclude `rclone.conf*`. Review the dry run for other private files, including hidden files. Use a trusted local directory without symbolic links. An account name must precede the colon, and remote paths must be relative to the account root.

## Automatic two-way sync

Choose a dedicated local folder and a separate subfolder in an account you control. Use an account that supports noninteractive access, reliable modification times and version moves. Inspect both locations before enabling sync. Starting a job immediately sends and receives files.

```sh
nexus-cloud sync start "$HOME/Reports" work:Team/Reports 300 --login
nexus-cloud sync status
nexus-cloud sync stop
nexus-cloud sync start
```

The first command saves one folder pair and starts a background worker. Omit `--login` to limit the worker to this session. On a persistent workspace, the login option lets the desktop call `sync resume` at startup. Stop disables that option and retains the folder pair. Restart it with `sync start --login` to re-enable automatic launch. A lock prevents duplicate workers. To choose another pair, stop the current job first.

Use an existing absolute local directory under your home without symlinks, hidden paths or a trailing slash. Choose a remote subfolder and omit its trailing slash. The interval is 60 through 86400 seconds after each cycle, defaulting to 300. Hidden files, hidden directories, `rclone.conf*` and `*.partial` are excluded. Keep other private files outside this folder.

Each cycle copies local changes first, then remote changes. [Rclone's update and backup options](https://rclone.org/docs/#backup-dir) skip newer destinations and preserve replaced files beside each folder. For example, look under `Reports.nexus-versions/<timestamp>-<id>/` on the side that received the change. Review those versions manually and budget storage for them. Deleting one copy restores it on the next cycle. Stop before intentionally removing or renaming files on both sides.

This policy depends on the devices' clocks and the provider's timestamp resolution. Changes with identical sizes and timestamps can go undetected. Use `nexus-cloud check` for a byte comparison. Simultaneous edits are not merged. Stop the worker before reconciling versions manually.

The worker limits each transfer pass to about 15 minutes and exits after three consecutive failed cycles. Check connectivity and the account via `nexus-cloud ls` before restarting. Status reports the current lock, login preference, latest cycle count, error count, exit code and time. The private `$HOME/.nexus-cloud` directory stores both folder paths and the interval. The worker discards transfer output and keeps a single status record without filenames or credentials.

## Phone and PC handoff

Use the same configured cloud folder on both devices, or add an [SFTP account](https://rclone.org/sftp/) in `nexus-cloud config` for a phone or PC running an SFTP service you control. Name it `phone`, provide the host, port and user, then select advanced options. Set `known_hosts_file` to a guest file containing the server's verified SSH host key. Check the key with the other device first. Limit that account to the folders you intend to share. The commands below assume that `DCIM` and `Handoff` are accessible relative to the account's home.

```sh
nexus-cloud ls phone:DCIM
nexus-cloud photos ./Trip phone:DCIM/Camera --dry-run
nexus-cloud photos ./Trip phone:DCIM/Camera
nexus-cloud send-note ./Directions.txt phone:Handoff/directions-1.txt
nexus-cloud receive-note ./Reply.txt phone:Handoff/reply-1.txt
```

Photo import requires a new local directory. It recursively selects JPG, JPEG, PNG, HEIC, HEIF, WebP, AVIF and DNG by extension, ignoring case. It skips files over 50 MiB and stops the transfer at 512 MiB. If interrupted, inspect the partial album and use a new directory for the next import. Imported formats may require a separate viewer.

Notes use explicit files. Both ends use the `.txt` extension. Use letters, numbers, underscores, hyphens and periods in the remote filename. Notes must be nonempty, at most 64 KiB and free of ASCII control characters except tabs and line endings. Choose a unique remote filename for each send. The client asks rclone to leave existing files immutable and refuses to replace a local note. Neither command accesses the clipboard. No background service or device discovery runs in the guest.

## Verification

Run `python -I tests/test_nexus_cloud.py --folders` on the build host. The disposable QEMU guest checks backend availability for all three providers, exercises nested transfers with an alias pointing at temporary storage, and performs a second round trip over loopback HTTPS WebDAV. The sync test shortens the minimum interval to one second and checks two-way changes, archived copies, deletion recovery, login resumption, duplicate prevention, stop and the retry limit. A guest-only SFTP server tests note transfers and photo selection with a temporary key pair. The alias tests also cover oversized note rejection, wildcard rejection, dry runs and local destination conflicts. A deliberate local edit triggers an expected size difference during the negative check. The test uses no real provider accounts and does not exercise live OAuth, provider quotas or token refresh.
