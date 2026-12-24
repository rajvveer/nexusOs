"""The root disk service nexus-diskd behind nexus-polkitd, and the session without block devices (desk3b, wave 3b).

python -I tests/test_x64_diskd.py WORK [--roots fat,ext4] [--smp 1,2] [--disk DESKTOP64.img] [--accel whpx|tcg]
                                       [--qmp-port 4930]

fat:  a qcow2 overlay on the desktop disk (--disk, read only; it needs media_install.py --groups disktools for the
      format/partition/LUKS groups) with /sbin/init = out/diskd_test_user.elf (root through /nexus/init-as-root);
ext4: a copy of out/apps64-ext4.img (no disk tools: those groups say SKIP).
Both get /usr/libexec/{nexus-diskd,nexus-polkitd,nexus-auth}, /usr/bin/udisksctl and accounts nexus (1000, sudo,
password) and alice (1001). QEMU (q35, NVMe root) attaches a 64 MiB USB stick (FAT32 "TESTSTICK" in an MBR partition
of type 0x0E, /HELLO.TXT), a 32 MiB USB stick (FAT16 "SPARE") which the host pulls out (QMP device_del) when the guest
says "DISKD TEST REMOVE SPARE NOW", and a 16 MiB second NVMe disk (FAT16 superfloppy "INTERNAL"). The checks are
arch/x86_64/diskd_test_user.c's; this script requires "[64] DISKD TEST ALL PASSED", the service's own log lines (the
polkit decisions, the unsafe-removal cleanup) and no kernel or user fault. Images live in WORK and are deleted."""
from pathlib import Path
import argparse, importlib.util, json, shutil, socket, struct, subprocess, sys, time
sys.path.insert(0, str(Path(__file__).resolve().parent))
from sha512_crypt import sha512_crypt  # noqa: E402
import nexus_paths  # noqa: E402
import overlay_stage  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
QEMU_IMG = r'C:\Program Files\qemu\qemu-img.exe'
ap = argparse.ArgumentParser(); ap.add_argument('work', type=Path); ap.add_argument('--smp', default='2'); ap.add_argument('--roots', default='fat,ext4')
ap.add_argument('--disk', type=Path, default=nexus_paths.desk_source())
ap.add_argument('--accel', default='whpx', choices=('whpx', 'tcg')); ap.add_argument('--qmp-port', type=int, default=4930)
args = ap.parse_args(); args.work.mkdir(parents=True, exist_ok=True)


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


ext4lib = load('diskd_ext4lib', ROOT / 'userland/ext4lib.py'); fatimage = load('diskd_fatimage', ROOT / 'tests/fatimage.py')
for need in ('diskd_test_user.elf', 'nexus-diskd.elf', 'nexus-polkitd.elf', 'nexus-auth.elf', 'udisksctl.elf', 'nexus64.img'):
    assert (OUT / need).exists(), f'build first (build.py build, desktop.py): missing {need}'

ACCOUNTS = (('nexus', 1000, True, 'nexusPass1', 'NexusSaltValue12'), ('alice', 1001, False, 'alicePass2', 'AliceSaltValue34'))
ETC = {
    'passwd': 'root:x:0:0:root:/root:/bin/bash\n' + ''.join(f'{n}:x:{u}:{u}:{n}:/home/{n}:/bin/bash\n' for n, u, _, _, _ in ACCOUNTS),
    'group': 'root:x:0:\ndisk:x:6:\nshadow:x:42:\nsudo:x:27:nexus\n' + ''.join(f'{n}:x:{u}:\n' for n, u, _, _, _ in ACCOUNTS),
    'shadow': 'root:%s:20000:0:99999:7:::\n' % sha512_crypt('rootSecret8', 'RootSaltValue123')
              + ''.join('%s:%s:20000:0:99999:7:::\n' % (n, sha512_crypt(p, s)) for n, _, _, p, s in ACCOUNTS)}
FILES = {'sbin/init': OUT / 'diskd_test_user.elf', 'usr/libexec/nexus-diskd': OUT / 'nexus-diskd.elf', 'usr/libexec/nexus-polkitd': OUT / 'nexus-polkitd.elf',
         'usr/libexec/nexus-auth': OUT / 'nexus-auth.elf', 'usr/bin/udisksctl': OUT / 'udisksctl.elf', 'nexus/init-as-root': b'1'}


def stick(path, size, fat_type, label, files):
    img = fatimage.FatImage.create(size - 2048 * 512, fat_type, label, cluster_sectors=1 if fat_type == 32 else None)
    for name, data in files.items(): img.put(name, data)
    raw = img.finish()
    with open(path, 'wb') as f:
        f.truncate(size); mbr = bytearray(512)
        struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x00\x02\x00', 0x0E, b'\xff\xff\xff', 2048, len(raw) // 512)   # 0x0E: never a root candidate
        mbr[440:444] = b'DSKD'; mbr[510:512] = b'\x55\xaa'; f.write(mbr); f.seek(2048 * 512); f.write(raw)


def superfloppy(path, size, label):
    img = fatimage.FatImage.create(size, 16, label); img.put('INSIDE.TXT', b'internal disk\n')
    path.write_bytes(img.finish().ljust(size, b'\0'))


def qmp(port, command):
    s = socket.create_connection(('127.0.0.1', port), timeout=10); f = s.makefile('rw')
    f.readline(); f.write(json.dumps({'execute': 'qmp_capabilities'}) + '\n'); f.flush(); f.readline()
    f.write(json.dumps(command) + '\n'); f.flush()
    for _ in range(20):
        line = f.readline()
        if '"return"' in line or '"error"' in line: s.close(); return line.strip()
    s.close(); return ''


failed = []
for root in args.roots.split(','):
    for smp in args.smp.split(','):
        tag = f'{root}-smp{smp}'; work = args.work / tag; shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
        serial = work / 'serial.log'; started = time.monotonic()
        stick(work / 'stick.img', 64 << 20, 32, 'TESTSTICK', {'HELLO.TXT': b'hello from the host\n'})
        stick(work / 'spare.img', 32 << 20, 16, 'SPARE', {'SPARE.TXT': b'spare\n'})
        superfloppy(work / 'internal.img', 16 << 20, 'INTERNAL')
        if root == 'fat':
            disk, fmt = work / 'root.qcow2', 'qcow2'
            staged = dict(FILES); staged.update({'etc/' + n: t.encode() for n, t in ETC.items()})
            overlay_stage.stage(args.disk, disk, staged)
        else:
            disk, fmt = work / 'root.img', 'raw'
            shutil.copyfile(OUT / 'apps64-ext4.img', disk); w = ext4lib.Writer(str(disk))
            try:
                for guest, source in FILES.items():
                    mode = 0o4755 if guest.endswith('nexus-auth') else 0o644 if guest.startswith('nexus/') else 0o755
                    if isinstance(source, bytes): w.put_bytes(source, guest, mode=mode, uid=0, gid=0)
                    else: w.put_file(str(source), guest, mode=mode, uid=0, gid=0)
                w.put_bytes(ETC['passwd'].encode(), 'etc/passwd', mode=0o644); w.put_bytes(ETC['group'].encode(), 'etc/group', mode=0o644)
                w.put_bytes(ETC['shadow'].encode(), 'etc/shadow', mode=0o640, uid=0, gid=42)
            finally: w.close()
        cpu = 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap'   # desk_vm.CPU
        accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', cpu] if args.accel == 'whpx' else ['-accel', 'tcg', '-cpu', 'max']
        command = [QEMU, *accel, '-machine', 'q35', '-m', '2048', '-smp', smp,
                   '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-boot', 'a',
                   '-drive', f'if=none,id=root,format={fmt},file={disk}', '-device', 'nvme,serial=nexusroot,drive=root',
                   '-drive', f'if=none,id=internal,format=raw,file={work / "internal.img"}', '-device', 'nvme,serial=nexusinternal,drive=internal',
                   '-device', 'qemu-xhci,id=xhci',
                   '-drive', f'if=none,id=stick,format=raw,file={work / "stick.img"}', '-device', 'usb-storage,bus=xhci.0,drive=stick,id=stickusb,removable=on',
                   '-drive', f'if=none,id=spare,format=raw,file={work / "spare.img"}', '-device', 'usb-storage,bus=xhci.0,drive=spare,id=spareusb,removable=on',
                   '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}', '-no-reboot',
                   '-qmp', f'tcp:127.0.0.1:{args.qmp_port},server,nowait', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
        p = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        removed = False; deadline = time.monotonic() + 900
        try:
            while p.poll() is None and time.monotonic() < deadline:
                time.sleep(1)
                text = serial.read_text(errors='replace') if serial.exists() else ''
                if not removed and 'DISKD TEST REMOVE SPARE NOW' in text:
                    print('    host: device_del spareusb ->', qmp(args.qmp_port, {'execute': 'device_del', 'arguments': {'id': 'spareusb'}}), flush=True); removed = True
            if p.poll() is None: p.kill()
            p.wait()
        finally:
            if p.poll() is None: p.kill(); p.wait()
        log = serial.read_text(errors='replace') if serial.exists() else ''
        for l in log.splitlines():
            if 'DISKD' in l or 'POLKIT' in l or 'FAULT' in l: print('   ', l.strip()[:220])
        ok = (p.returncode == 33 and '[64] DISKD TEST ALL PASSED' in log and 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log
              and 'DISKD UNSAFE REMOVAL source=/dev/' in log and 'POLKIT QUERY uid=1000 action=org.freedesktop.udisks2.filesystem-mount peer=0 -> AUTHORIZED' in log)
        if root == 'fat': ok = ok and '[64] DISKD FORMATTED dev=' in log and 'DISKD TEST SKIP' not in log
        shutil.rmtree(work, ignore_errors=True) if ok else [f.unlink() for f in work.glob('*.im*')] + [f.unlink() for f in work.glob('*.qcow2')]
        if ok: print(f'PASS {tag} in {time.monotonic() - started:.0f} s', flush=True)
        else: failed.append(tag); print(f'FAIL {tag} (exit {p.returncode})\n' + log[-3000:], flush=True)
print(('FAIL diskd: ' + ','.join(failed)) if failed else 'PASS diskd: root disk service, polkit, no session block devices, hostile requests', flush=True)
sys.exit(1 if failed else 0)
