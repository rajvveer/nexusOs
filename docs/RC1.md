# NexusOS 5.1 RC1

This branch is for local qualification on x86-64 in QEMU. The candidate name identifies a Git revision. It does not change the signed update sequence in `arch/x86_64/RELEASE`. Record the commit ID with each test result. Use disposable test disks throughout.

## Desktop

Open **System Settings → System Health**. Type `recovery`, `drivers` or `compatibility` in Settings search to find it. The left and right arrows switch tabs and F5 refreshes the checks when the search box is inactive. The sidebar scrolls independently of the selected page.

- **Recovery** shows the latest report, opens the local archive, Disk Utility and Software, and lets you review login items. **Use Safe Mode** sets a one-session preference. You can cancel it before restarting. A newly recorded kernel panic also selects Safe Mode once when the desktop can save the acknowledgement. The boot option `nexus.safe=1` requests it on each boot where that option is present.
- Safe Mode skips login items, cloud sync and Android startup. The user's login and password, accessibility support, system services and explicit startup command stay in effect. It requires a working kernel and desktop. For a failed update the UEFI loader can return to the prior boot slot. For damaged filesystems use offline recovery.
- **Drivers** reports devices, driver names when available and audio information. Use Software for firmware packages and kernel updates. **Apps** checks runtime entry points and offers package searches. A detected runtime does not guarantee that a particular application works.
- In the battery panel, **Low Power on battery** is optional for the current session. It uses Balanced on AC and Low Power on battery when events and both profiles are available. Choosing a profile manually stops automatic switching.

Set a password on each administrator account before using privileged features. Passwordless accounts can set their own first password. The broker requires a password for administrator privileges.

## Disks and updates

For an offline FAT32 to ext4 upgrade, set `NEXUS_RESTORE_REPO` to a protected absolute path on the host to require a verified restore point before conversion. The default flow already keeps the old disk until the upgrade is accepted. The [recovery guide](RECOVERY.md) describes resetting into a new image, preserving selected personal folders, and cancelling a pending upgrade when restoring. Restore points contain the complete unencrypted disk. Use protected storage. The tool supports raw FAT32 and ext4 images, and cannot read an encrypted root.

Online core updates use A/B slots. They do not snapshot user data. Follow the [release procedure](UPDATE_RELEASE.md) for signing, staging and verifying the feed. Check the key on a clean guest before enabling distribution. Keep private keys outside the checkout and the VM.

## Qualification

1. Build debug and release kernels and the Aurora desktop. Run `python -I tests/ci.py host` and `python -I tests/ci.py boot`. The host checks include backup, recovery, upgrade restore points and disposable signed feed packaging. Python needs Pillow and cryptography.
2. With a disposable FAT32 desktop run `tests/test_aurora_health.py WORK --disk DESK` for the simulated panic, manual request and normal boot. Run `tests/test_x64_aurora_power.py` with a disposable image staged with this desktop. Follow each script's header for prerequisites.
3. Verify installer and upgrade flows, admin authorization, guest and UI update tests, including rejected and failed trials. In the upgrade test, `--memory 2048` sets a 2 GiB guest limit. The migration comparison excludes the large directories and real profiles listed in the test.
4. Record boot, free memory, idle load, app launch, Chrome scrolling, audio and input latency with `tests/test_x64_perf.py`. Record load on the host too. Regressions need a repeatable before and after comparison.
5. Run the desktop soak for at least 24 hours, including sleep, wake and network loss. Inspect failed steps and application crashes as well as kernel memory growth. Test ext4, FAT and update power interruptions separately.
6. Retain logs for each revision. Resolve failures, complete the independent review described in [SECURITY.md](../SECURITY.md) and verify the signed production feed before public distribution. A local VM result does not establish hardware coverage.
