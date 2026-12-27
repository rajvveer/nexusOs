"""dma-buf screen capture on Aurora's GPU path (virgl): ext-image-copy-capture-v1 and wlr-screencopy (v3) with
zwp_linux_dmabuf_v1 buffers (arch/x86_64/aurora_screencopy.c + aurora_dmabuf.c, desk3b), driven by /bin/dmacaptest
(arch/x86_64/dmacap_user.c).

python -I tests/test_aurora_capture_dmabuf.py [WORK] [--disk DESKTOP64.img] [--smp N] [--qmp-port N] [--gpu-cache DIR]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf, aurora-app, the client, the verified Mesa
virgl userland of gpu_userland.files() and ~/.aurora/screen-capture.conf allowing the client) boots on QEMU virtio-vga-gl
with a hidden SDL GL window. The client checks: the capture globals and the render node; ext: a shm capture, the
dma-buf constraints (dmabuf_device = the render node, XRGB8888 with the LINEAR modifier), a dma-buf capture (a
virtio-gpu resource made on the render node and exported) holding the shm capture's pixels, a wrong-size dma-buf
refused (failed: buffer_constraints); wlr-screencopy: buffer + linux_dmabuf + buffer_done, shm and dma-buf copies
with the same pixels, copy_with_damage (damage + ready), and last a wrong-size buffer = the invalid_buffer protocol
error. Aurora's log must show both kinds of target (CAPTURE FRAME ... buffer=dmabuf, WLR SCREENCOPY FRAME ...
buffer=dmabuf); no kernel or user fault, no virtio-gpu error.
"""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import nexus_paths  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
def option(name, default):
    return argv[argv.index(name) + 1] if name in argv else default
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or not argv[i - 1].startswith('--'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('capture_dmabuf')
DISK = Path(option('--disk', str(nexus_paths.desk_source())))
SMP = int(option('--smp', '2')); QMP = int(option('--qmp-port', '4934'))
GPU_CACHE = Path(option('--gpu-cache', str(nexus_paths.cache('gpu'))))
assert 'new folder' not in str(DISK).lower(), 'never boot the real desktop disk'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


WORK.mkdir(parents=True, exist_ok=True)
for old in WORK.iterdir():
    if old.is_file() and old.suffix in ('.log', '.qcow2', '.png', '.ppm', '.json'): old.unlink()
overlay = WORK / 'overlay.qcow2'; serial = WORK / 'serial.log'
text = lambda: serial.read_bytes().decode('latin1') if serial.exists() else ''
process = None
try:
    files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/dmacaptest': OUT / 'dmacap_user.elf',
             'nexus/desktop.args': b'--aurora\n/bin/dmacaptest\n10\n',
             'home/nexus/.aurora/screen-capture.conf': b'# System Settings > Privacy > Screen Recording\nallow=/bin/dmacaptest\n'}
    files.update(aurora_vm.module('dmacap_gpu', ROOT / 'arch/x86_64/gpu_userland.py').files(GPU_CACHE))
    overlay_stage.stage(DISK, overlay, files)   # the desktop disk itself is never written
    for stale in GPU_CACHE.glob('ws_gpu_stage_*'): shutil.rmtree(stale, ignore_errors=True)   # gpu_userland.files()' staging copies (plain files)
    build = aurora_vm.module('dmacap_build', ROOT / 'arch/x86_64/build.py')
    accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', aurora_vm.CPU] if aurora_vm.whpx_usable() else ['-accel', 'tcg', '-cpu', 'max']
    command = [aurora_vm.QEMU, *accel, '-smp', str(SMP), '-m', '2048',
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={overlay},format=qcow2,if=ide', '-boot', 'a', '-vga', 'none', '-device', 'virtio-vga-gl',
               '-display', 'sdl,gl=on', '-netdev', 'user,id=network', '-device', 'rtl8139,netdev=network',
               '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-serial', f'file:{serial}',
               '-qmp', f'tcp:127.0.0.1:{QMP},server=on,wait=off', '-no-reboot']
    process = subprocess.Popen(command, stdout=(WORK / 'qemu.log').open('wb'), stderr=subprocess.STDOUT, startupinfo=build.hidden_startup())
    print('VM', process.pid, flush=True)
    try: build.unthrottle(process.pid)
    except Exception: pass
    end = time.time() + 600
    while time.time() < end and process.poll() is None and 'DMACAP DONE' not in text() and 'KERNEL_FAULT' not in text(): time.sleep(1)
    log = text()
    lines = re.findall(r'^DMACAP (\S+) (PASS|FAIL) ?([^\n]*)', log, re.M)
    for name, state, detail in lines: check('dmacaptest: ' + name, state == 'PASS', detail)
    done = re.search(r'DMACAP DONE passed=(\d+) failed=(\d+)', log)
    check('the client ran every check (>= 11)', done and int(done.group(1)) + int(done.group(2)) >= 11, done and done.group(0))
    check('Aurora: the virgl GPU path is up (zwp_linux_dmabuf_v1 on the render node), no upload failed',
          re.search(r'\[64\] AURORA DMABUF zwp_linux_dmabuf_v1( \+ wl_drm)? on /dev/dri/renderD128', log) and 'AURORA DMABUF upload failed' not in log, re.findall(r'[^\n]*(?:DMABUF|VIRTIO-GPU)[^\n]*', log)[:4])
    check('Aurora copied into dma-buf targets on both protocols', re.search(r'AURORA CAPTURE FRAME output \S+ \d+x\d+ frames=\d+ buffer=dmabuf', log) and
          re.search(r'AURORA WLR SCREENCOPY FRAME \S+ \d+x\d+ buffer=dmabuf', log), re.findall(r'[^\n]*(?:CAPTURE FRAME|WLR SCREENCOPY FRAME)[^\n]*', log)[:6])
    check('no kernel or user fault, no virtio-gpu error', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log and 'VIRTIO-GPU error' not in log,
          re.findall(r'[^\n]*(?:_FAULT|VIRTIO-GPU error)[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    if process:
        try: aurora_vm.Qmp(QMP).cmd('quit')
        except Exception: pass
        try: process.wait(30)
        except subprocess.TimeoutExpired: process.kill(); process.wait()
    overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
