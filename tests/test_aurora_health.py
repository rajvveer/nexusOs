"""System Health on a disposable overlay across three boots.
python -I tests/test_aurora_health.py WORK --disk TEST_DESKTOP.img [--tcg]
"""
import argparse
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import desk_vm
import overlay_stage

OUT = ROOT / "arch/x86_64/out"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("work", type=Path)
parser.add_argument("--disk", type=Path, required=True)
parser.add_argument("--tcg", action="store_true")
args = parser.parse_args()
work = args.work.resolve()
work.mkdir(exist_ok=True, parents=True)
overlay = work / "health.qcow2"
if overlay.exists():
    raise FileExistsError(overlay)
script = b"#!/bin/sh\nexport AURORA_UI_TRACE=1\nexec /bin/aurora-app settings health\n"
report = b"crash-test.txt panic simulated recovery test\n"
files = {
    "sbin/init": OUT / "desktop.elf", "bin/aurora-app": OUT / "aurora_app.elf",
    "nexus/desktop.args": b"--aurora\n/bin/sh\n/home/nexus/health-test.sh\n",
    "home/nexus/health-test.sh": script,
    "home/nexus/.config/autostart/health-probe.desktop":
        b"[Desktop Entry]\nType=Application\nName=Health probe\nExec=/bin/true\n",
    "nexus/crash/LATEST": report, "var/log/nexus-crash/LATEST": report,
}
overlay_stage.stage(args.disk, overlay, files)
app = "nexus.settings"
try:
    for index, cause in enumerate(("panic", "requested", "normal"), 1):
        vm = desk_vm.DeskVm(work / f"boot{index}", args.disk, heads=1, accel="tcg" if args.tcg else "whpx",
                            smp=2, usb=True, vnc_heads=[], overlay=overlay, keep_overlay=True)
        try:
            vm.wait("AURORA READY", seconds=180)
            vm.wait(r"SETTINGS PAGE health", seconds=45)
            vm.control(app, "Use Safe Mode", seconds=25)
            text = vm.text()
            expected = int(index != 3)
            assert f"SYSTEM HEALTH safe={expected} next=0 report=1" in text
            assert re.search(r"SYSTEM HEALTH .*runtimes=[1-9]", text)
            if expected:
                assert f"AURORA SAFE SESSION cause={cause}" in text
                assert "AUTOSTART name=health-probe.desktop" not in text
            else:
                assert "AURORA SAFE SESSION" not in text
                vm.wait("AUTOSTART name=health-probe.desktop", seconds=15)
            if index == 1:
                vm.shot("recovery")
                for tab in ("Drivers", "Apps", "Recovery"):
                    mark = len(vm.text())
                    vm.press(app, tab)
                    vm.wait("SYSTEM HEALTH tab=" + tab, after=mark, seconds=12)
                    time.sleep(.25)
                    vm.shot("tab-" + tab)
                for button, value in (("Use Safe Mode", 1), ("Cancel request", 0), ("Use Safe Mode", 1)):
                    mark = len(vm.text())
                    vm.press(app, button)
                    vm.wait(f"SYSTEM HEALTH safe=1 next={value}", after=mark, seconds=12)
                print("PASS tabs, schedule, cancel and reschedule")
            assert "KERNEL_FAULT" not in vm.text() and "USER_FAULT" not in vm.text()
            print("PASS", cause, "startup and login item policy")
        finally:
            vm.close()
finally:
    overlay.unlink(missing_ok=True)
print("PASS System Health recovery")
