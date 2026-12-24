"""Cross-build liburing's example programs io_uring-cp, io_uring-test and link-cp (liburing 2.15, pinned in
kabi3-lock.json) for the guest with zig cc, against the library objects build_liburing.py left in LIB_DIR.
usage: python -I tests/conformance/build_uring_examples.py SRC_DIR LIB_DIR OUT_DIR"""
import subprocess, sys
from pathlib import Path
src, lib, out = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
out.mkdir(parents=True, exist_ok=True)
zig = str(Path(__file__).resolve().parents[2] / 'tools' / 'zig-x86_64-windows-0.15.2' / 'zig.exe')   # this tree's zig
cpp = ['-D_GNU_SOURCE', '-D__SANE_USERSPACE_TYPES__', '-I' + str(src / 'src/include'), '-include', str(src / 'config-host.h'),
       '-D_LARGEFILE_SOURCE', '-D_FILE_OFFSET_BITS=64']
objs = [str(lib / ('lib_' + n + '.o')) for n in ('setup', 'queue', 'register', 'syscall', 'version')]
bad = 0
for name in ('io_uring-cp', 'io_uring-test', 'link-cp'):
    r = subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', *cpp, '-O2', '-w', '-s', str(src / 'examples' / (name + '.c')), *objs,
                        '-o', str(out / name)], capture_output=True, text=True)
    print(name, 'ok' if r.returncode == 0 else 'FAILED ' + r.stderr[-1500:]); bad += r.returncode != 0
sys.exit(1 if bad else 0)
