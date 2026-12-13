"""Exercise the native GPU window code with synthetic PCIe config space."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='nexus-aperture-') as tmp:
    exe = Path(tmp) / 'gpu-memory.exe'
    subprocess.run([root / 'tools/zig-x86_64-windows-0.15.2/zig.exe', 'cc', '-target', 'x86_64-windows-gnu',
                    '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fno-sanitize-recover=all', root / 'tests/gpu_memory_test.c', '-o', exe], check=True)
    subprocess.run([exe], check=True, timeout=30)
