"""Cross-build the kernel.org rseq selftests (tools/testing/selftests/rseq, Linux v6.12.1) for the guest's glibc 2.41
with zig cc, as the Makefile does: librseq.so (rseq.c) and the tests linked against it with rpath ./ (rseq.c's weak
__rseq_* definitions must not sit in the executable: there they would interpose glibc's and break its threads). Output: OUT/*.t-free names as the Makefile's.
usage: python -I tests/conformance/build_rseq.py SRC_DIR(…/src/rseq) OUT_DIR"""
import subprocess
import sys
from pathlib import Path

ZIG = str(Path(__file__).resolve().parents[2] / 'tools' / 'zig-x86_64-windows-0.15.2' / 'zig.exe')   # this tree's zig
INC = str(Path(__file__).resolve().parent / 'rseq_inc')   # linux/compiler.h stand-in
src = Path(sys.argv[1]); out = Path(sys.argv[2]); out.mkdir(parents=True, exist_ok=True)
targets = {
    'basic_test': ('basic_test.c', []),
    'basic_percpu_ops_test': ('basic_percpu_ops_test.c', []),
    'basic_percpu_ops_mm_cid_test': ('basic_percpu_ops_test.c', ['-DBUILDOPT_RSEQ_PERCPU_MM_CID']),
    'param_test': ('param_test.c', []),
    'param_test_benchmark': ('param_test.c', ['-DBENCHMARK']),
    'param_test_compare_twice': ('param_test.c', ['-DRSEQ_COMPARE_TWICE']),
    'param_test_mm_cid': ('param_test.c', ['-DBUILDOPT_RSEQ_PERCPU_MM_CID']),
    'param_test_mm_cid_benchmark': ('param_test.c', ['-DBUILDOPT_RSEQ_PERCPU_MM_CID', '-DBENCHMARK']),
    'param_test_mm_cid_compare_twice': ('param_test.c', ['-DBUILDOPT_RSEQ_PERCPU_MM_CID', '-DRSEQ_COMPARE_TWICE']),
}
failed = 0
r = subprocess.run([ZIG, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', '-Wall', '-s', '-shared', '-fPIC', '-Wl,-soname,librseq.so', '-I', str(src), '-I', INC,
                    str(src / 'rseq.c'), '-lpthread', '-ldl', '-o', str(out / 'librseq.so')], capture_output=True, text=True)
print('librseq.so', 'ok' if r.returncode == 0 else 'FAILED')
if r.returncode: print(r.stderr[-2000:]); sys.exit(1)
for name, (main, defs) in targets.items():
    cmd = [ZIG, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', '-Wall', '-s', '-I', str(src), '-I', INC, *defs,
           str(src / main), '-L', str(out), '-Wl,-rpath=./', '-lpthread', '-ldl', '-lrseq', '-o', str(out / name)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    print(name, 'ok' if r.returncode == 0 else 'FAILED')
    if r.returncode:
        failed += 1; print(r.stderr[-2000:])
sys.exit(1 if failed else 0)
