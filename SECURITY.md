# Security and release checks

NexusOS is under development. The December 2026 review was internal and covered selected parts of the native x86-64 system. An independent external audit is still outstanding. Results from one revision or one guest configuration apply only to that combination.

## Report a vulnerability

Keep vulnerability details out of public issues, forks and pull requests. If you already have a private channel with the maintainer, use it. Otherwise, [request a private contact method](https://github.com/rajvveer/nexusOs/issues/new?title=Private%20contact%20request&body=Please%20provide%20a%20private%20way%20to%20contact%20the%20maintainer.). Leave the public request generic. Do not include the affected component, technical details, logs, screenshots or personal contact information.

In the private report, include the revision, boot mode, test configuration and a minimal reproduction. Remove credentials, account data and signing material from logs.

## Safe evaluation

- Use a disposable QEMU disk and a separate test account. Keep real browser profiles, credentials, signing keys and personal files off the test disk.
- Set a password for each administrator. The authorization broker rejects administrative requests from accounts without a password, including on legacy FAT32 desktops. Setting a first password for your own account remains available. See [the authorization service](arch/x86_64/nexus_polkitd.c).
- With multiple disks, set `root=PARTUUID=...` to select the intended root partition explicitly. Automatic ext4 discovery depends on probe order. Selecting a partition does not authenticate its contents. See [root selection](arch/x86_64/ext4_dev.c) and [device identifiers](arch/x86_64/fsprobe.c).

## What changed during the review

| Area | Changes and regression coverage |
| --- | --- |
| Process and mount namespaces | Namespace quota handling, read-only virtual directories, file lifetimes across unlink and bind mounts, and same-device mount detection in `openat2`. See [mount namespace tests](arch/x86_64/mntns_user.c) and [Linux ABI tests](arch/x86_64/kabi3_user.c). |
| I/O and IPC | Reference lifetimes during asynchronous I/O and splice, Unix socket memory accounting and Binder progress reporting. Recheck under concurrent load and on multiple CPU counts. |
| Desktop and services | Session and authorization checks, Wi-Fi service startup and client resource limits. Simulated devices and local policy tests cover only the configurations exercised. |
| Storage and updates | Filesystem recovery, validation of downloaded update bundles and A/B slot rollback. Interruptions in QEMU cover individual write and boot sequences. They do not establish storage hardware behavior. |

## Update policy

On supported UEFI installations with a direct ext4 root, [the timer](arch/x86_64/services/nexus-update-fetch.timer) starts the [updater](arch/x86_64/services/nexus-update). The default `AUTO=download` checks for a newer version and downloads it for verification. Installation and restart require a separate decision. Set `AUTO=check` or `AUTO=off` in `/etc/nexus/update.conf` to limit automatic downloads.

Before shipping, verify the installed release key and the signed index and bundle served by the configured source on a clean guest. Exercise a failed trial boot and verify that the previous slot starts again. A local test feed can check the client and rollback behavior without proving that the public feed is available or trusted.

## Evidence to collect before release

Record the Git commit and configuration with each result. Run [host and boot CI](tests/ci.py), the namespace and container tests, desktop authorization and session tests, and the host, guest and UI update tests. Repeat the extended desktop run and power interruptions on the exact release candidate. Retain the results of failed cases and rerun affected checks after fixes. Separate VM evidence, physical-device results and independent review in release notes.
