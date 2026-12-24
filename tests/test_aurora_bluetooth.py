"""Run the Bluetooth page and Object Push sender with synthetic management, SDP and OBEX peers.
Usage from repository root: python -I tests/test_aurora_bluetooth.py
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ZIG = ROOT / "tools/zig-x86_64-windows-0.15.2/zig.exe"


def main():
    with tempfile.TemporaryDirectory(prefix="nexus-bt-page-") as tmp:
        exe = Path(tmp) / "bt-page.exe"
        keys = Path(tmp) / "include/xkbcommon"   # only the key names: the SDK's other headers are glibc's
        keys.mkdir(parents=True)
        shutil.copy(ROOT / "arch/x86_64/out/desktop-sdk/usr/include/xkbcommon/xkbcommon-keysyms.h", keys)
        subprocess.run([
            str(ZIG), "cc", "-target", "x86_64-windows-gnu", "-std=c11",
            "-DNEXUS_HOSTED=1", "-O1", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", str(keys.parent),
            str(ROOT / "tests/aurora_bluetooth_test.c"), "-o", str(exe)
        ], check=True)
        subprocess.run([str(exe)], check=True, timeout=30)


if __name__ == "__main__":
    main()
