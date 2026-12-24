"""Cross-build liburing's library and test suite for the NexusOS guest (glibc, x86-64) with zig cc.
The source tree must be configured first (sh ./configure --cc=zigcc.sh --cxx=zigcxx.sh --use-libc).
usage: python -I tests/conformance/build_liburing.py SRC_DIR OUT_DIR"""
import concurrent.futures, re, subprocess, sys
from pathlib import Path
src, out = Path(sys.argv[1]), Path(sys.argv[2])
out.mkdir(parents=True, exist_ok=True)
zig = str(Path(__file__).resolve().parents[2] / 'tools' / 'zig-x86_64-windows-0.15.2' / 'zig.exe')   # this tree's zig
target = ['-target', 'x86_64-linux-gnu.2.36']
cpp = ['-D_GNU_SOURCE', '-D__SANE_USERSPACE_TYPES__', '-I' + str(src / 'src/include'), '-include', str(src / 'config-host.h'),
       '-D_LARGEFILE_SOURCE', '-D_FILE_OFFSET_BITS=64']
def run(args):
    r = subprocess.run(args, capture_output=True, text=True)
    return r.returncode, r.stderr[-3000:]
objs = []
for name in ('setup', 'queue', 'register', 'syscall', 'version'):
    o = out / ('lib_' + name + '.o')
    code, err = run([zig, 'cc', *target, *cpp, '-O2', '-Wno-unused-parameter', '-fno-stack-protector', '-c', str(src / 'src' / (name + '.c')), '-o', str(o)])
    if code: print('LIB FAIL', name, err); sys.exit(1)
    objs.append(str(o))
helpers = out / 'helpers.o'
code, err = run([zig, 'cc', *target, *cpp, '-O2', '-DLIBURING_BUILD_TEST', '-Wno-unused-parameter', '-c', str(src / 'test/helpers.c'), '-o', str(helpers)])
if code: print('HELPERS FAIL', err); sys.exit(1)
make = (src / 'test/Makefile').read_text()
block = make[make.index('test_srcs := \\'):]
block = block[:block.index('\n\n')]
tests = re.findall(r'([\w.+-]+\.(?:c|cc))', block)
tests += ['statx.c', 'sq-full-cpp.cc']
tests = sorted(set(t for t in tests if (src / 'test' / t).exists()))
def build(name):
    stem = name.rsplit('.', 1)[0]; target_file = out / (stem + '.t')
    compiler = 'c++' if name.endswith('.cc') else 'cc'
    extra = ['-std=c++11'] if name.endswith('.cc') else []
    code, err = run([zig, compiler, *target, *cpp, *extra, '-O2', '-DLIBURING_BUILD_TEST', '-Wno-unused-parameter', '-Wno-sign-compare',
                     '-w', '-s', str(src / 'test' / name), str(helpers), *objs, '-lpthread', '-o', str(target_file)])
    return name, code, err
failed = []
with concurrent.futures.ThreadPoolExecutor(4) as pool:
    for name, code, err in pool.map(build, tests):
        if code: failed.append(name); print('BUILD FAIL', name, err.splitlines()[-1] if err else '')
print(f'built {len(tests) - len(failed)} of {len(tests)} tests; failed: {failed}')
