"""The kernel's 802.11 layer against anybody in radio range, on this PC and without a VM (tests/wifi_host_test.c): a station,
an access point and a third radio that hears and sends everything, once with virtual radios and once with the data path of the
RZ616 adapter. What has to work, parts of frames, a key that is installed twice, no data in clear, and 150 lines of random frames.

    python -I tests/test_wifi_host.py [FIRST COUNT]      other lines, from seed FIRST (a failure names its seed)"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
KERNEL = ROOT / 'arch/x86_64'
SOURCES = ['mt7922dma.c', 'mt7922fw.c', 'mt7922mac.c', 'mt7922station.c']   # (wifi.c is included by the test)

with tempfile.TemporaryDirectory(prefix='nexus-wifi-') as directory:
    program = Path(directory) / 'wifi.exe'
    compiler = [str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc', '-target', 'x86_64-windows-gnu', '-std=gnu11', '-O1', '-DNEXUS_NATIVE64=1', '-DNEXUS_HOST_TEST=1',
                '-D__USE_MINGW_ANSI_STDIO=1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fno-sanitize-recover=all']
    subprocess.run([*compiler, str(ROOT / 'tests/wifi_host_test.c'), *(str(KERNEL / name) for name in SOURCES), '-ldbghelp', '-o', str(program)], check=True)
    result = subprocess.run([str(program), *sys.argv[1:]], capture_output=True, text=True, errors='replace', timeout=3600 if len(sys.argv) > 1 else 240)
    print(result.stdout[-6000:], result.stderr[-3000:])
    assert result.returncode == 0 and 'cases PASSED' in result.stdout and 'WIFI HOST PASSED' in result.stdout, f'exit {result.returncode & 0xFFFFFFFF:#x}'
print('PASS 802.11 layer against anybody in radio range')
