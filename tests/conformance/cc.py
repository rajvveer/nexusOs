"""Compile-check kernel C files of this tree (arch/x86_64) with build.py's kernel flags (no link).
usage: python -I tests/conformance/cc.py file.c [file.c ...]"""
import subprocess, sys
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests')); import nexus_paths  # noqa: E402
HERE = ROOT / 'arch' / 'x86_64'
zig = ROOT / 'tools' / 'zig-x86_64-windows-0.15.2' / 'zig.exe'
flags = ['cc', '-target', 'x86_64-freestanding-none', '-std=c11', '-O2', '-DNEXUS_NATIVE64=1',
         '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fno-pic',
         '-fno-delete-null-pointer-checks', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
         '-mno-red-zone', '-mno-sse', '-mno-sse2', '-mno-mmx', '-msoft-float',
         '-Wall', '-Wextra', '-Werror']
out = nexus_paths.runs('kabi3-cc'); out.mkdir(parents=True, exist_ok=True)
bad = 0
for name in sys.argv[1:]:
    src = HERE / name
    r = subprocess.run([str(zig), *flags, '-c', str(src), '-o', str(out / (src.stem + '.o'))], capture_output=True, text=True)
    if r.returncode:
        bad += 1; print('==', name); print(r.stderr[-6000:])
    else:
        print('ok', name, (out / (src.stem + '.o')).stat().st_size)
sys.exit(1 if bad else 0)
