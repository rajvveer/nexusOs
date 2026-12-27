# Preparing the NexusOS stable update

Run these checks from the repository root. Use a fresh work path without spaces.
Python needs `cryptography`. The full host exercise also uses a POSIX shell,
GNU tar and utilities, Perl and OpenSSL. On Windows put Git for Windows'
`usr/bin` first on PATH.

```sh
python -I tests/test_update_feed.py WORK
```

This builds a disposable signed fixture, verifies the four upload files and
serves them over loopback HTTPS. The real `nexus-update` script runs with
test paths under WORK. It downloads, waits for approval, installs from cache,
handles a simulated rollback and accepts a successful retry. Host replacements
stand in for wget, sqv, dpkg and privileged operations. Use `--package-only`
for the Python checks alone. Neither mode needs release keys or a system image.

Run `tests/test_x64_update.py WORK1 --base BASE` and
`tests/test_x64_update_ui.py WORK2 --base BASE` with Python in the VM queue.
Use the disposable installed base from `tests/test_x64_services.py --keep-disk`.
These tests exercise UEFI trials, automatic rollback and the Software UI.

## Release operator

1. Set `arch/x86_64/RELEASE` higher than the deployed version in dpkg order.
   Check UTC against the last published channel date. Clients refuse older
   indices and skip versions they already run. Build and test this exact tree
   with `build.py build` and `aurora.py build` in `arch/x86_64`.
2. On the signing machine use the existing release and Secure Boot keys for
   this installation. Keep them outside the working tree and release directory.
   Start with a new output path. Supply actual release notes.

```sh
python -I arch/x86_64/update_bundle.py release candidate.nxu
python -I arch/x86_64/update_bundle.py stage candidate-feed --bundle candidate.nxu --note "Describe the changes here"
python -I arch/x86_64/update_bundle.py preflight candidate-feed
```

3. Stage creates a new directory only after all checks pass. Preflight can
   also run on a separate machine with the trusted public keys. It checks the
   expected channel and version, signed index, signed manifest, payloads,
   kernel signature and image, optional loader and SHA256SUMS. Defaults
   are `stable` and the tree's RELEASE. Match `--channel` and `--version`
   overrides across staging and preflight. Use `verify DIR` for archives
   containing several channels.
4. Review the candidate before authorizing publication. The default client
   source is `https://github.com/rajvveer/nexusOs/releases/latest/download`.
   Keep the four files together under their exact names in each latest release.
   They are the versioned `.nxu`, `nexusos-stable.txt`, its `.sig` and
   `SHA256SUMS`. The packaging commands above are offline.

## Client checks

In a disposable UEFI guest with an accessible ext4 root and /boot on that
root, configure the test feed in `/etc/nexus/update.conf`. Inspect
`nexus-update status`, check for updates and download in Software. Confirm the
version and notes before installing. Restart and check status again. A successful
trial becomes the default. A failed trial returns to the preceding slot and
automatic downloads skip that failed version. Ship any correction with a
higher version and a fresh index date. The bundle updates core boot files,
Aurora init and an optional loader. Debian packages and installed service
scripts require their own distribution path.
