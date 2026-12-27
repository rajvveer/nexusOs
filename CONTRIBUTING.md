# Contributing to NexusOS

New to the project? Reproduce a bug, clarify a build step, add a regression test or fix a small issue. For a larger change, discuss the scope in an issue first.

**Report vulnerabilities privately** using [SECURITY.md](SECURITY.md). Keep sensitive details out of public issues, forks and pull requests.

## Start a change

NexusOS is proprietary. Read sections 1 and 4 of the [license](LICENSE) before you start. You may build, test and fix NexusOS to contribute back to this repository. You may use a public GitHub fork for that pull request. This permission does not cover general redistribution or independent releases. Submit only work you have the right to contribute under section 4.

[Fork NexusOS](https://github.com/rajvveer/nexusOs/fork) and clone your fork. In the new clone, add the official repository as `upstream` once. Start each change from its latest `main`, replacing `fix/short-description` with a descriptive branch name.

```powershell
git remote add upstream https://github.com/rajvveer/nexusOs.git
git fetch upstream
git switch --no-track -c fix/short-description upstream/main
```

Keep the change focused. Follow the style of nearby code and add a test for the bug when possible.

## Test your change

Run commands from the repository root. For documentation, check the links and examples you changed. For code, choose checks that exercise your change.

You can run the [Nexus Fork package test](tests/test_nexus_fork_package.py) with Python 3.14 alone, without building the OS or starting a VM.

```powershell
python -I tests/ci.py host --only fork-package
```

## Build and boot on Windows

For the native x86-64 build, use Python 3.14 with pip, Rust 1.88 or newer with Cargo and rustup, and QEMU at `C:\Program Files\qemu\qemu-system-x86_64.exe`. The first build needs internet access to download Zig, NASM and Debian packages.

Use a disposable QEMU guest with test data only. Never attach a physical disk or use real credentials or signing keys. Stop any VM using the build outputs before rebuilding.

In an active Python virtual environment, install the packages used by [GitHub Actions](.github/workflows/build.yml), build the system and run one [kernel boot test](tests/test_x64.py).

```powershell
python -m pip install pillow==12.3.0 cryptography==49.0.0
rustup target add x86_64-unknown-none
python -I arch/x86_64/build.py build
python -I tests/test_x64.py arch/x86_64/out/smoke --only max
```

For desktop changes, also run `python -I arch/x86_64/aurora.py build`. For broader coverage, run `python -I tests/ci.py host` and `python -I tests/ci.py boot`. See [the test runner](tests/ci.py) for the names accepted by `--only`.

## Open a pull request

Review your diff and commit your changes. Leave generated images, build outputs, logs and secrets out of the commit.
Push the feature branch to your fork with `git push -u origin HEAD` and open a pull request against `rajvveer/nexusOs:main`. Describe the problem and the fix, link any related issue and list the checks you ran with their results. Mention anything you could not test.

Before merging, keep the branch up to date with `main`, resolve review conversations and wait for the GitHub Actions `build` check to pass. Maintainers decide what to merge. The branch rules do not require a minimum number of approvals.
