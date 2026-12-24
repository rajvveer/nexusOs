"""The kernel's Bluetooth stack against a hostile peer and a program without rights, on this PC and without a VM
(tests/bt_host_test.c). The cases are the ones of `hw64 hostile` in arch/x86_64/bluez_user.c, cut out of that program, so
what is added there for the VM campaign (tests/test_x64_bluez.py, cases hostile and hostile_smp) runs here as well. Then two
devices pair and talk to each other: what must work, a device that lies, and 200 lines with damaged packets.

    python -I tests/test_bt_host.py [-v]                 -v: with the kernel's messages
    python -I tests/test_bt_host.py line FIRST COUNT     only the damaged lines, from seed FIRST (a failure names its seed)"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
KERNEL = ROOT / 'arch/x86_64'
SOURCES = ['bluetooth.c', 'bt_alg.c', 'bt_crypto.c', 'bt_l2cap.c', 'bt_mgmt.c', 'bt_rfcomm.c', 'bt_smp.c']
PARTS = [('struct sockaddr_l2 {', 'static bool parse_addr('), ('static int set_security(', 'static int echo_loop('),
         ('/* ---------- hostile peer:', "/* ---------- BlueZ's tester programs")]


def hostile():
    """The parts of bluez_user.c that the test runs, with their line numbers."""
    text = (KERNEL / 'bluez_user.c').read_text(encoding='utf-8'); result = []
    for first, end in PARTS:
        assert text.count(first) == 1 and text.count(end) == 1, f'bluez_user.c has changed: {first} ... {end}'
        begin = text.index(first); result.append(f'#line {text.count(chr(10), 0, begin) + 1} "bluez_user.c"\n{text[begin:text.index(end)]}')
    return '\n'.join(result)


with tempfile.TemporaryDirectory(prefix='nexus-bt-') as directory:
    work = Path(directory); program = work / 'bt.exe'; (work / 'hostile.inc').write_text(hostile(), encoding='utf-8')
    compiler = [str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc', '-target', 'x86_64-windows-gnu', '-std=gnu11', '-O1', '-DNEXUS_NATIVE64=1',
                '-D__USE_MINGW_ANSI_STDIO=1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fno-sanitize-recover=all']
    subprocess.run([*compiler, '-I', str(work), str(ROOT / 'tests/bt_host_test.c'), *(str(KERNEL / name) for name in SOURCES), '-ldbghelp', '-o', str(program)], check=True)
    result = subprocess.run([str(program), *sys.argv[1:]], capture_output=True, text=True, errors='replace', timeout=3600 if 'line' in sys.argv else 240)
    print(result.stdout[-6000:], result.stderr[-3000:])
    wanted = ['BT HOST PASSED'] if 'line' in sys.argv else ['BZ HOSTILE PASSED', 'two devices PASSED', 'BT HOST PASSED']
    assert result.returncode == 0 and all(text in result.stdout for text in wanted), f'exit {result.returncode & 0xFFFFFFFF:#x}'
print('PASS Bluetooth stack against a hostile peer')
