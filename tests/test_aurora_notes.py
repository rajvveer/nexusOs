"""Exercise the native Notes editor without opening a user file or a display."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='nexus-notes-') as directory:
        executable = Path(directory) / 'notes.exe'
        subprocess.run([str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc',
                        '-target', 'x86_64-windows-gnu', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fno-sanitize-recover=all',
                        str(ROOT / 'tests/aurora_notes_test.c'), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True, timeout=15)
