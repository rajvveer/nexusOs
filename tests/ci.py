"""The checks that run on every pull request (.github/workflows/build.yml); the same command works on any PC.

    python -I tests/ci.py host [--work DIR] [--only NAME,...]     kernel, desktop and tool code on this PC, no VM (a few minutes)
    python -I tests/ci.py boot [--work DIR] [--only NAME,...]     the built kernel in QEMU without hardware virtualisation

The lists are written out by hand: a test belongs here only when it writes nothing outside its work directory, needs no
installed desktop disk and gives the same answer on a slow machine. The full campaigns are in docs/DEVELOPMENT_NOTES.md.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import os
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
HOST = {   # name: (seconds allowed, command)
    'ahci': (300, ['test_ahci_sim.py']), 'nvme': (300, ['test_nvme_sim.py']), 'ethernet': (300, ['test_nic_sim.py']),
    'sound': (300, ['test_hda_codec.py']), 'ide-fat': (300, ['test_ata_wait.py']), 'cache': (300, ['test_cache_writeback.py']),
    'cpufreq': (300, ['test_cpufreq_host.py']), 'acpi-ec': (300, ['test_acpi_ec_host.py']), 'wifi-firmware': (300, ['test_mt7922fw.py']),
    'update-slots': (300, ['test_uefi_abslot.py']),
    'update-feed': (300, ['test_update_feed.py', '{work}', '--package-only']),
    'backup': (300, ['test_nexus_backup.py']), 'recovery': (300, ['test_nexus_recovery.py']),
    'fork-package': (90, ['test_nexus_fork_package.py']), 'fork-card': (90, ['test_nexus_fork_card.py']),
    'fork-desktop': (180, ['test_nexus_fork.py']), 'fork-launcher': (90, ['test_nexus_fork_ui.py']),
    'ghost-model': (90, ['test_nexus_ghost_model.py']), 'ghost-api': (90, ['test_nexus_ghost_api.py']),
    'ghost-permission': (90, ['test_nexus_ghost_consent.py']), 'ghost-guide': (90, ['test_nexus_ghost_preview.py']),
    'ghost-bridge': (90, ['test_nexus_ghost.py']), 'ghost-ocr': (90, ['test_nexus_ghost_ocr.py']),
    'ghost-controls': (90, ['test_nexus_ghost_guide.py']),
    'ghost-position': (90, ['test_nexus_ghost_float.py']), 'ghost-glass': (90, ['test_nexus_ghost_glass.py']),
    'ghost-dictation': (90, ['test_nexus_ghost_dictate.py']),
    'ghost-live': (90, ['test_nexus_ghost_live.py']), 'ghost-bar': (90, ['test_nexus_ghost_live_ui.py']),
    'upgrade-restore': (300, ['test_upgrade_restore_point.py']),
    # more of the kernel and of what starts it
    'usb-classes': (300, ['test_usbclass_sim.py']), 'input': (300, ['test_input.py']), 'network': (300, ['test_native_network.py']),
    'gpu-memory': (300, ['test_gpu_memory.py']), 'sound-abi': (300, ['test_sound_abi.py']), 'boot-image': (300, ['test_x64_image.py']),
    'uefi-display': (300, ['test_uefi_gop.py']), 'session-choice': (300, ['test_fw_session.py']),
    # the desktop's code that needs no screen
    'desktop-damage': (300, ['test_aurora_damage.py']), 'desktop-drawing': (300, ['test_aurora_graphics.py']), 'desktop-gestures': (300, ['test_aurora_gestures.py']),
    'desktop-popups': (300, ['test_popup_position.py']), 'desktop-search': (300, ['test_task_search.py']), 'desktop-bluetooth': (300, ['test_aurora_bluetooth.py']),
    'terminal-monitor': (300, ['test_aurora_models.py']), 'local-files': (300, ['test_local_file.py']), 'devtools-json': (300, ['test_inspect_json.py']),
    # the tools that make disks
    'rootfs-import': (300, ['test_nexus_rootfs.py']), 'disk-overlay': (300, ['test_overlay_base.py']),
    'downloads': (300, ['test_downloads_host.py']), 'bluetooth': (300, ['test_bt_host.py']), 'wifi': (300, ['test_wifi_host.py']),
}
BOOT = {
    'kernel': (900, ['test_x64.py', '{work}']),
    'linux-abi': (900, ['test_x64_kabi3.py', '{work}', '--only', 'smp2', '--accel', 'tcg']),
    'fuse': (900, ['test_x64_fuse.py', '{work}', '--only', 'smp2', '--accel', 'tcg']),
    'block-io': (900, ['test_x64_blockio.py', '{work}']),
    'ext4': (1200, ['test_x64_ext4.py', '{work}', '--accel', 'tcg', '--no-scripts']),
}


def run(name, limit, command, work):
    folder = work / name; folder.mkdir(parents=True, exist_ok=True); log = work / (name + '.txt'); start = time.monotonic()
    command = [sys.executable, '-I', '-X', 'utf8', '-u', ROOT / 'tests' / command[0], *(item.replace('{work}', str(folder)) for item in command[1:])]
    environment = {**os.environ, 'NEXUS_RUNS': str(folder)}
    with log.open('wb') as output:
        process = subprocess.Popen([str(item) for item in command], cwd=ROOT, stdout=output, stderr=subprocess.STDOUT, env=environment)
        try: code = process.wait(limit)
        except subprocess.TimeoutExpired:
            if sys.platform == 'win32': subprocess.run(['taskkill', '/F', '/T', '/PID', str(process.pid)], capture_output=True)   # its VM as well
            process.kill(); process.wait(); code = 'no end after %d s' % limit
    seconds = time.monotonic() - start
    print(f"{'PASS' if code == 0 else 'FAIL'} {name} ({seconds:.0f} s)" + ('' if code == 0 else f': {code}'), flush=True)
    if code != 0: print(log.read_text('utf-8', 'replace')[-6000:], flush=True)
    return name, code == 0, seconds


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('suite', choices=['host', 'boot']); parser.add_argument('--work', type=Path, default=ROOT / 'arch/x86_64/out/ci')
    parser.add_argument('--only', default=''); options = parser.parse_args()
    suite = HOST if options.suite == 'host' else BOOT; names = [n for n in options.only.split(',') if n] or list(suite)
    unknown = [n for n in names if n not in suite]
    if unknown: parser.error('no such check: ' + ', '.join(unknown))
    work = options.work.resolve() / options.suite
    # VMs one after another (a guest that shares its processors with another one runs into the time limits of the tests; test_x64.py has none and runs two)
    with ThreadPoolExecutor(max(2, (os.cpu_count() or 2) // 2) if options.suite == 'host' else 1) as pool:
        results = list(pool.map(lambda name: run(name, *suite[name], work), names))
    if os.environ.get('GITHUB_STEP_SUMMARY'):
        with open(os.environ['GITHUB_STEP_SUMMARY'], 'a', encoding='utf-8') as page:
            page.write(f'### Checks: {options.suite}\n\n| Check | Result | Seconds |\n|---|---|---|\n')
            page.writelines(f"| {name} | {'passed' if good else '**failed**'} | {seconds:.0f} |\n" for name, good, seconds in results)
    bad = [name for name, good, _ in results if not good]
    print(f"{'FAIL' if bad else 'PASS'} {options.suite}: {len(results) - len(bad)} of {len(results)} checks passed" + (' - failed: ' + ', '.join(bad) if bad else ''))
    return 1 if bad else 0


if __name__ == '__main__': sys.exit(main())
