"""Check offline launcher suggestions with no desktop session."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='nexus-search-') as directory:
        executable = Path(directory) / 'task.exe'
        subprocess.run([str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc',
                        '-target', 'x86_64-windows-gnu', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fno-sanitize-recover=all',
                        str(ROOT / 'tests/task_search_test.c'), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True, timeout=15)
