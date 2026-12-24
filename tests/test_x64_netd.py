"""The root network service nexus-netd + nexus-polkitd, and the session without network rights (sec3, wave 3).

python -I tests/test_x64_netd.py WORK [--smp 1,2] [--roots fat,ext4]

For each root type (a FAT32 copy of out/apps64.img, an ext4 copy of out/apps64-ext4.img) and CPU count the disk gets
/sbin/init = out/netd_test_user.elf (arch/x86_64/netd_test_user.c, root through /nexus/init-as-root),
/usr/libexec/{nexus-netd,nexus-polkitd,nexus-auth}, accounts nexus (1000, sudo, password) and alice (1001), and the
session's old /home/nexus/.aurora/network.conf, which nexus-netd must not take over (every program of the user can write
it). The driver starts the broker and netd as Aurora's root phase does and checks (netd_test_user.c): uid 1000 gets EPERM
for rtnetlink/nftables/SIOCSIF*/TUN/sysctl changes; netd answers AUTH-REQUIRED to SET and APPLY, refuses a wrong password,
applies a broker-authorized change (kept 5 minutes), denies a non-administrator, lets root change without a dialog, and
the firewall's table is there all the time while settings are applied again; hostile netd and broker requests are
refused; on FAT32 /var/lib/nexus is root-private and /etc/nexus root-writable. QEMU TCG (-cpu max), user networking with
an e1000e (DHCP lease 10.0.2.15)."""
from pathlib import Path
import argparse, importlib.util, shutil, subprocess, sys, time
sys.path.insert(0, str(Path(__file__).resolve().parent))
from sha512_crypt import sha512_crypt  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
ap = argparse.ArgumentParser(); ap.add_argument('work', type=Path); ap.add_argument('--smp', default='1,2'); ap.add_argument('--roots', default='fat,ext4')
args = ap.parse_args(); args.work.mkdir(parents=True, exist_ok=True)
def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m
fatput = load('netd_fatput', ROOT / 'userland/fatput.py'); ext4lib = load('netd_ext4lib', ROOT / 'userland/ext4lib.py')
for need in ('netd_test_user.elf', 'nexus-netd.elf', 'nexus-polkitd.elf', 'nexus-auth.elf'):
    assert (OUT / need).exists(), f'build first (arch/x86_64/desktop.py): missing {need}'

ACCOUNTS = (('nexus', 1000, True, 'nexusPass1', 'NexusSaltValue12'), ('alice', 1001, False, 'alicePass2', 'AliceSaltValue34'))
ETC = {
    'passwd': 'root:x:0:0:root:/root:/bin/bash\n' + ''.join(f'{n}:x:{u}:{u}:{n}:/home/{n}:/bin/bash\n' for n, u, _, _, _ in ACCOUNTS),
    'group': 'root:x:0:\nshadow:x:42:\nsudo:x:27:nexus\n' + ''.join(f'{n}:x:{u}:\n' for n, u, _, _, _ in ACCOUNTS),
    'shadow': 'root:%s:20000:0:99999:7:::\n' % sha512_crypt('rootSecret8', 'RootSaltValue123')
              + ''.join('%s:%s:20000:0:99999:7:::\n' % (n, sha512_crypt(p, s)) for n, _, _, p, s in ACCOUNTS)}
SESSION = '# Managed by NexusOS Aurora Network settings\ndhcp=1\nstatic4=\ndns=\nfirewall=1\nallow_tcp=22,8080\nslaac=1\nstatic6=\n'

def fat_disk(path):
    shutil.copyfile(OUT / 'apps64.img', path); staged = args.work / 'staged'; staged.mkdir(exist_ok=True)
    for name, text in ETC.items(): (staged / name).write_text(text, newline='\n')
    (staged / 'session').write_text(SESSION, newline='\n'); (staged / 'marker').write_bytes(b'1')
    fatput.main(['fatput', str(path), 'mkdir', 'usr/libexec', 'mkdir', 'home/nexus/.aurora', 'mkdir', 'var/lib',
                 'put', str(OUT / 'netd_test_user.elf'), 'sbin/init', 'put', str(OUT / 'nexus-netd.elf'), 'usr/libexec/nexus-netd',
                 'put', str(OUT / 'nexus-polkitd.elf'), 'usr/libexec/nexus-polkitd', 'put', str(OUT / 'nexus-auth.elf'), 'usr/libexec/nexus-auth',
                 *[x for n in ETC for x in ('put', str(staged / n), 'etc/' + n)], 'put', str(staged / 'session'), 'home/nexus/.aurora/network.conf',
                 'put', str(staged / 'marker'), 'nexus/init-as-root'])
    shutil.rmtree(staged)

def ext4_disk(path):
    shutil.copyfile(OUT / 'apps64-ext4.img', path); w = ext4lib.Writer(str(path))
    try:
        w.put_file(str(OUT / 'netd_test_user.elf'), 'sbin/init', mode=0o755, uid=0, gid=0)
        w.put_file(str(OUT / 'nexus-netd.elf'), 'usr/libexec/nexus-netd', mode=0o755, uid=0, gid=0)
        w.put_file(str(OUT / 'nexus-polkitd.elf'), 'usr/libexec/nexus-polkitd', mode=0o755, uid=0, gid=0)
        w.put_file(str(OUT / 'nexus-auth.elf'), 'usr/libexec/nexus-auth', mode=0o4755, uid=0, gid=0)
        w.put_bytes(ETC['passwd'].encode(), 'etc/passwd', mode=0o644); w.put_bytes(ETC['group'].encode(), 'etc/group', mode=0o644)
        w.put_bytes(ETC['shadow'].encode(), 'etc/shadow', mode=0o640, uid=0, gid=42)
        w.put_bytes(SESSION.encode(), 'home/nexus/.aurora/network.conf', mode=0o644, uid=1000, gid=1000)
        w.put_bytes(b'1', 'nexus/init-as-root', mode=0o644)
    finally: w.close()

failed = []
for root in args.roots.split(','):
    for smp in args.smp.split(','):
        tag = f'{root}-smp{smp}'; disk = args.work / (tag + '.img'); serial = args.work / (tag + '.log'); serial.unlink(missing_ok=True)
        (fat_disk if root == 'fat' else ext4_disk)(disk)
        command = [QEMU, '-cpu', 'max', '-m', '1024', '-smp', smp, '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
                   '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
                   '-netdev', 'user,id=n0', '-device', 'e1000e,netdev=n0', '-serial', f'file:{serial}', '-no-reboot',
                   '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
        started = time.monotonic()
        p = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try: p.wait(timeout=360)
        except subprocess.TimeoutExpired: p.kill(); p.wait()
        log = serial.read_text(errors='replace') if serial.exists() else ''
        disk.unlink(missing_ok=True)
        lines = [l for l in log.splitlines() if 'NETD' in l or 'POLKIT' in l or 'NETWORK SETTINGS' in l or 'FAULT' in l]
        for l in lines: print('   ', l.strip()[:200])
        ok = p.returncode == 33 and '[64] NETD TEST ALL PASSED' in log and 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log
        ok = ok and 'allow_tcp=22,8080' not in log   # (the boot step's line names the settings it applied)
        if ok: print(f'PASS {tag} in {time.monotonic() - started:.0f} s', flush=True)
        else: failed.append(tag); print(f'FAIL {tag} (exit {p.returncode})\n' + log[-4000:], flush=True)
print(('FAIL netd: ' + ','.join(failed)) if failed else 'PASS netd: root network service, authorization, hostile requests', flush=True)
sys.exit(1 if failed else 0)
