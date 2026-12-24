"""The parts of the Aurora applications that need neither a window nor the guest, on the build machine with checks for
undefined behaviour: the terminal's screen and the activity monitor's /proc parsers."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(name, folder, *sources):
    executable = Path(folder) / (name + '.exe')
    subprocess.run([str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc', '-target', 'x86_64-windows-gnu',
                    '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fno-sanitize-recover=all', str(ROOT / 'tests' / (name + '.c')), *[str(ROOT / 'arch/x86_64' / source) for source in sources],
                    '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True, timeout=60)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='nexus-models-') as directory:
        run('aurora_tty_test', directory, 'aurora_vt.c')
        run('aurora_monitor_test', directory)
