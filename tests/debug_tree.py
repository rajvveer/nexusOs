"""A test tree that boots the DEBUG kernel (stab3, wave 3): every test reads arch/x86_64/out/nexus64.img & co., so the
debug kernel gets its own copy of the tree with the debug images under the usual names.

    python -I arch/x86_64/build.py build --debug          # out/*-debug.* (the release images stay as they are)
    python -I tests/debug_tree.py DEST                     # DEST/NexusOS: this tree + the debug kernel as out/nexus64.img ...
    python -I C:\\...\\w3_suite.py --agent NAME DEST/NexusOS RUNS full   (or any test script of DEST/NexusOS/tests)

The copy mirrors the sources, tests and out/ (without disk images other than apps64*.img); tools/ and
out/chrome-root are junctions to this tree's ones (shared, read only). Running it again refreshes the copy. The debug
kernel prints "[64] KDEBUG ..." (lockdep, sanitizer), "[64] KMEMLEAK ..." and "[64] WATCHDOG ..." reports; scan a
run's logs with `python -I tests/debug_tree.py --scan RUNS_DIR`."""
from pathlib import Path
import os, re, shutil, subprocess, sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
DEBUG = {'kernel-debug.elf': 'kernel.elf', 'kernel-debug-flat.bin': 'kernel-flat.bin', 'kernel-debug.bin': 'kernel.bin', 'nexus64-debug.img': 'nexus64.img',
         'nexus64-debug-uefi.img': 'nexus64-uefi.img', 'efiboot-debug.img': 'efiboot.img', 'nexus64-debug.iso': 'nexus64.iso',
         'boot2-debug.bin': 'boot2.bin'}   # its kernel_sectors field matches the debug kernel.bin (usb-image, osinstall)
REPORT = re.compile(r'\[64\] (KDEBUG|KMEMLEAK|WATCHDOG)[: ].*')


def junction(link, target):
    if link.exists() or link.is_symlink():
        return
    subprocess.run(['cmd', '/c', 'mklink', '/J', str(link), str(target)], check=True, capture_output=True)


def make(dest):
    for name in DEBUG:
        if not (OUT / name).is_file():
            raise SystemExit(f'missing out/{name}: run python -I arch/x86_64/build.py build --debug first')
    tree = Path(dest).resolve() / 'NexusOS'; tree.mkdir(parents=True, exist_ok=True)
    # a destination from an earlier run holds the tools / out/chrome-root junctions: unlink them first, else robocopy /MIR
    # purges THROUGH them (2026-11-15: the real tools folder was emptied that way). rmdir removes only the link.
    for link in (tree / 'tools', tree / 'arch/x86_64/out/chrome-root'):
        if link.is_junction() or link.is_symlink():
            link.rmdir()
    # stab3 r2: and refuse to mirror over any other junction/symlink left in the destination (never purge through one)
    for dirpath, dirnames, _ in os.walk(tree, followlinks=False):
        for d in dirnames:
            p = Path(dirpath) / d
            if p.is_junction() or p.is_symlink():
                raise SystemExit(f'junction in the destination: {p} - remove the link (rmdir) before refreshing the debug tree')
    # /XJ: never follow junctions (tools, out/chrome-root are recreated as junctions below); /XD also by NAME (stab3 r2):
    # a destination directory excluded only by its source path still counts as "extra" for /MIR
    skip_files = ['*.qcow2', 'desktop64*.img', '*.raw', '*.ppm', 'disk*.img']
    r = subprocess.run(['robocopy', str(ROOT), str(tree), '/MIR', '/XJ', '/NFL', '/NDL', '/NJH', '/NJS', '/NP',
                        '/XD', str(ROOT / 'tools'), str(OUT / 'chrome-root'), str(OUT / 'data'), '.git', 'tools', 'chrome-root',
                        '/XF', *skip_files], capture_output=True, text=True)
    if r.returncode >= 8:
        raise SystemExit('robocopy failed: ' + r.stdout[-2000:] + r.stderr[-2000:])
    junction(tree / 'tools', (ROOT / 'tools').resolve())
    if (OUT / 'chrome-root').exists():
        junction(tree / 'arch/x86_64/out/chrome-root', (OUT / 'chrome-root').resolve())
    for source, target in DEBUG.items():
        shutil.copyfile(OUT / source, tree / 'arch/x86_64/out' / target)
    (tree / 'arch/x86_64/out/DEBUG_KERNEL.txt').write_text('out/nexus64*.img, kernel.bin/.elf are the debug kernel (tests/debug_tree.py)\n')
    print('debug tree:', tree)
    return tree


def scan(runs):
    """Every KDEBUG / KMEMLEAK / WATCHDOG report line in the serial logs and outputs below RUNS, grouped by kind."""
    seen = {}
    for path in Path(runs).rglob('*'):
        if not path.is_file() or path.suffix.lower() in ('.img', '.qcow2', '.ppm', '.raw', '.iso', '.fd', '.png', '.pcap', '.tar'):
            continue
        try:
            text = path.read_text(errors='replace')
        except OSError:
            continue
        for m in REPORT.finditer(text):
            line = m.group(0).strip()
            if 'BUG:' in line or 'unreferenced object' in line or 'INFO: task' in line or 'soft lockup' in line or 'waited' in line:
                seen.setdefault(line, []).append(str(path))
    for line, where in sorted(seen.items()):
        print(f'{len(where):4d}  {line[:200]}')
        print(f'      e.g. {where[0]}')
    print(f'{len(seen)} distinct report lines')
    return 1 if seen else 0


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--scan':
        sys.exit(scan(sys.argv[2]))
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    make(sys.argv[1])
