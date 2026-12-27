# Nexus Fork for Windows

## Try the cricket challenge

1. Extract the entire Windows kit to a local drive. Windows x64, Python 3.11 or later with Tk, and QEMU for Windows in `C:\Program Files\qemu` are required. Allow 2 GiB of guest memory and roughly 500 MiB of disk space to start. The included lab uses two virtual CPUs. Hardware acceleration is optional.
2. Open **Try Cricket Lab.cmd**. Read the lesson, select **Import lesson**, then **Launch desktop**. The first launch creates a private library in `%LOCALAPPDATA%\NexusFork\Library`.
3. In the Nexus Fork window, open **Terminal** and type `python3 score.py`. You need one more run. Pick **score.py** in the Fork window and choose **Edit in Notes**. Change the second ball from 0 to 1. Press Ctrl+S and run the script again.
4. Use **Shut Down** in the NexusOS menu. In the Windows launcher, choose **Save checkpoint**, name it `Won`, and select **Save**. Pick the checkpoint and choose **Fork here** to try another result. **Restore** first saves your current disk as an `undo-` checkpoint.

**Start Nexus Fork.cmd** opens your library. **Demo** makes a new Python and shell exercise. **New project** imports individual local text files. A clean guest starts in Nexus Fork. If you close that window, run `/bin/aurora-app fork` from the guest Terminal.

## Share a lesson

Choose **Share files** after shutting down. Pick specific files, enter a chapter label such as `12:40`, and review the full content, title and chapter. **Save package** writes a new `.nxfork` file. The Windows launcher can also save a self-contained HTML lesson or copy a short data link. Anyone who has the file or link can read the contents. Share only work you intend to disclose.

The recipient uses **Import package** or **Paste data link**. Each import makes a clean copy with the Aurora Lab v1 tools. There is no account, remote fetch, automatic script execution, browser protocol registration, shared host folder or guest networking. A data link contains the project bytes and must be pasted into Nexus Fork. Large projects travel by file. The HTML preview works without NexusOS.

**Build course** combines 2 to 12 reviewed packages, up to 2 MiB together, with the same project title and distinct chapter labels. Use fixed-width timestamps such as `00:00`, `06:20`, `12:40` for chronological sorting. Select the files, verify the chapter list and save a new HTML page. You can open a specific chapter by appending `#chapter-3` to the page address. A chapter is a creator-defined point in a tutorial. No video service is connected.

## What stays private

| Action | Scope |
| --- | --- |
| Fork a copy | All local guest disk state, including any personal data. The copy uses its own writable overlay and the same verified read-only base. |
| Checkpoint and restore | Guest disk state when shut down. Apps, RAM and running processes do not resume. Three recent automatic pre-boot points are retained, protecting the original recovery point after an unconfirmed shutdown. Manual and undo checkpoints remain. |
| Export | Selected original project filenames from `/home/nexus/Project`, their current text, title, chapter, lab format and checksum. New or renamed files are excluded. Start a new project to change the allowed names. |
| Import | Fresh lab from the local kit. No sender disk, other installed software, accounts, cookies or home folders are copied. Packages cannot supply a kernel, VM options or commands. |

Use the library only from a trusted Windows account. The disks, checkpoints and packages are unencrypted. Keep the full library together, including `.runtime`, when making an offline backup. Closing the VM window can interrupt writes. If shutdown is unconfirmed, use **Fork here** on a pre-boot checkpoint before experimenting further.

A project has up to 24 UTF-8 source or text files, 256 KiB each and 1 MiB total. Use simple ASCII filenames up to 48 characters, with extensions such as .py, .sh, .txt or .md. The guest includes a minimal Python 3.13 runtime, a shell, basic command line tools, Notes and Files. Other accepted source languages can be read as text. Additional language runtimes, pip, Chrome and third-party desktop applications are outside this lab. Script contents need human review even when the checksums match. Common credential patterns are rejected, but secret detection is incomplete. A SHA-256 checksum detects changes and does not authenticate an author.

## Developer commands

Build the x64 kernel and Aurora first. The offline lab builder uses the locked packages in `tools/chrome-packages` and a local Debian mirror with a `pool` directory. Python packages are pinned in `arch/x86_64/fork-python-lock.json`. The optional desktop cache holds the font package from `desk-lock.json`. Each build writes a new destination. No installed desktop image is an input.

```text
python -I arch/x86_64/nexus_fork_runtime.py arch/x86_64/out/fork-runtime --apt-cache DEBIAN --desk-cache DESK
build.bat fork gui
build.bat fork demo Lab
build.bat fork checkpoint Lab Intro
build.bat fork clone Lab Student --checkpoint Intro
build.bat fork launch Student
build.bat fork rollback Student CHECKPOINT
build.bat fork export Lab sample.nxfork hello.py --chapter 12:40
build.bat fork inspect sample.nxfork
build.bat fork import Second sample.nxfork
build.bat fork card sample.nxfork sample.html
build.bat fork course course.html first.nxfork second.nxfork
python -I arch/x86_64/nexus_fork_kit.py KIT --apt-cache DEBIAN --desk-cache DESK
python -I tests/ci.py host --only fork-package,fork-card,fork-desktop,fork-launcher
python -I tests/test_nexus_fork_boot.py WORK --kit KIT
```

The CLI takes explicit filenames and skips the launcher's visual review. Use `--root DIR` before the command to keep a separate library. Use only a trusted runtime. A local kit carries component notices under `arch/x86_64/out/fork-runtime/licenses`. This is a private evaluation build. Public release, third-party distribution review, signing, payments, hosted links and cloud storage are separate work.
