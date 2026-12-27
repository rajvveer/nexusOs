"""Kernel CRNG (arch/x86_64/random.c): entropy sources, readiness, the user ABI and the persistent seed file.

Each case boots the native kernel under QEMU (TCG, so the CPU model is exact: `-cpu max` has RDRAND/RDSEED, `-cpu qemu64`
has neither) with the /nexus/test-random campaign, which runs /bin/random64 (arch/x86_64/random_user.c) as the user and
then as root. Cases:
  cpu        -cpu max, 1 and 2 CPUs: initialized by RDSEED/RDRAND (random.trust_cpu default on) before any process
  trustoff   -cpu max random.trust_cpu=off: RDRAND mixed but not credited -> the jitter source initializes it
  jitter     -cpu qemu64 (no RDRAND/RDSEED), 2 CPUs: CPU-jitter entropy initializes it at boot (time reported)
  virtio     -cpu qemu64 random.jitter=off + virtio-rng-pci: initialized by virtio-rng
  unready    -cpu qemu64 random.jitter=off random.irq_credit=off: NOT ready -> EAGAIN paths, then blocked readers
             (getrandom, read, poll, epoll as uid 1000) are woken by root's RNDADDENTROPY; a signal interrupts one
  seed-ext4  ext4 root, a creditable root:root 0600 seed file, no other credited source: initialized by the seed; the
             file is rewritten (new payload, creditable once ready) at load and at shutdown
  seed-ext4-mode / seed-ext4-flag / seed-ext4-off: 0644 file / flag clear / random.seed_credit=0 -> not credited
  seed-fat   FAT32 root, creditable seed: credited (/var/lib/nexus is root-private on FAT32), refreshed; uid 1000 cannot open it
  seed-create  a disk with /sbin/init but no /var/lib/nexus stays byte-identical; with the directory a seed is created
Usage: python -I tests/test_x64_random.py WORKDIR [--only case,case]"""
from pathlib import Path
import argparse, hashlib, importlib.util, os, re, shutil, struct, subprocess, sys, time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
parser = argparse.ArgumentParser()
parser.add_argument('work', type=Path)
parser.add_argument('--only', default='')
args = parser.parse_args()
WORK = args.work; WORK.mkdir(parents=True, exist_ok=True)

def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module); return module
fatput = load('fatput', ROOT / 'userland/fatput.py')
ext4lib = load('ext4lib', ROOT / 'userland/ext4lib.py')
SEED = 'var/lib/nexus/random-seed'
FORBIDDEN = ('[64] FAIL', 'KERNEL_FAULT', 'uncontained', 'RANDOM USER FAIL', 'panic')

def seed_bytes(flags, fill=0xA5):
    return b'NXSEED01' + struct.pack('<II', flags, 512) + bytes([fill]) * 512

def fat_read(disk, path):
    f = fatput.Fat32(str(disk), readonly=True)
    try:
        parts = path.split('/'); cur = f.lookup_dir(parts[:-1]); hit = f.find_name(cur, parts[-1])
        if not hit: return None
        e = hit[2]; first = (struct.unpack_from('<H', e, 20)[0] << 16) | struct.unpack_from('<H', e, 26)[0]
        return f.read_chain(first, struct.unpack_from('<I', e, 28)[0])
    finally: f.f.close()

def fat_exists(disk, path):
    f = fatput.Fat32(str(disk), readonly=True)
    try:
        parts = path.split('/')
        try: cur = f.lookup_dir(parts[:-1])
        except (Exception, SystemExit): return False   # fatput raises SystemExit for a missing directory
        return cur is not None and f.find_name(cur, parts[-1]) is not None
    finally: f.f.close()

def ext4_read(disk, path):
    fs = ext4lib.Ext4(str(disk))
    try:
        ino = fs.lookup(path)
        if ino is None: return None, None
        inode = fs.read_inode(ino); return fs.read_file(inode), inode
    finally: fs.close()

def boot(tag, disk, cpu='max', smp=1, cmdline='', extra=(), timeout=600):
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [QEMU, '-cpu', cpu, '-m', '1024', '-smp', str(smp),
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide',
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', *extra]
    if cmdline: command += ['-fw_cfg', 'name=opt/nexus/cmdline,string=' + cmdline.replace(',', ',,')]
    started = time.monotonic()
    p = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try: out = p.communicate(timeout=timeout)[0]
    except subprocess.TimeoutExpired:
        p.kill(); out = p.communicate()[0]
        raise AssertionError(f'{tag}: timed out\n' + serial.read_text(errors='replace')[-4000:])
    log = serial.read_text(errors='replace')
    for line in log.splitlines():
        if 'RANDOM' in line or 'FAIL' in line or 'FAULT' in line: print('   ', line.strip()[:220])
    assert p.returncode == 33, (tag, p.returncode, out[-2000:], log[-4000:])
    for bad in FORBIDDEN: assert bad not in log, (tag, bad, log[-4000:])
    assert '[64] RANDOM CAMPAIGN PASSED' in log, (tag, log[-4000:])
    assert 'selftest=pass' in log, tag
    print(f'  {tag}: {time.monotonic() - started:.1f} s', flush=True)
    return log

def fat_disk(tag, mode, seed=None):
    disk = WORK / (tag + '.img'); shutil.copyfile(OUT / 'apps64.img', disk)
    marker = WORK / 'marker'; marker.write_bytes(mode.encode())
    fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-random'])
    if seed is not None:
        s = WORK / 'seed.bin'; s.write_bytes(seed)
        fatput.main(['fatput', str(disk), 'mkdir', 'var/lib/nexus'])
        fatput.main(['fatput', str(disk), 'put', str(s), SEED])
    return disk

def ext4_disk(tag, mode, seed=None, seed_mode=0o600, uid=0):
    disk = WORK / (tag + '.img'); shutil.copyfile(OUT / 'apps64-ext4.img', disk)
    w = ext4lib.Writer(str(disk))
    try:
        w.put_bytes(mode.encode(), 'nexus/test-random', mode=0o644)
        if seed is not None: w.put_bytes(seed, SEED, mode=seed_mode, uid=uid, gid=uid)
    finally: w.close()
    return disk

def ready_source(log):
    m = re.search(r'\[64\] RANDOM crng init done source=(\S+) uptime_ms=(\d+)', log)
    return (m.group(1), int(m.group(2))) if m else (None, None)

def first_init_line(log):   # the readiness must precede the first user process
    ready = log.find('crng init done'); first = log.find('[64] LOADING ')
    return ready >= 0 and (first < 0 or ready < first)

cases = {}
def case(f): cases[f.__name__.replace('_', '-')] = f; return f

@case
def cpu():
    for smp in (1, 2):
        disk = fat_disk(f'cpu-smp{smp}', '0')
        log = boot(f'cpu-smp{smp}', disk, cpu='max', smp=smp)
        assert ready_source(log)[0] == 'cpu' and first_init_line(log), log[-3000:]
        assert 'rdrand=yes' in log and 'RANDOM USER PASS mode=0' in log and 'RANDOM USER PASS mode=r' in log
        assert 'RANDOM seed file' not in log, 'test disks without /sbin/init get no seed file'
        disk.unlink()

@case
def trustoff():
    disk = fat_disk('trustoff', '0')
    log = boot('trustoff', disk, cpu='max', cmdline='random.trust_cpu=off')
    assert 'trust_cpu=off' in log and ready_source(log)[0] == 'jitter' and first_init_line(log), log[-3000:]
    disk.unlink()

@case
def jitter():
    disk = fat_disk('jitter', '0')
    log = boot('jitter', disk, cpu='qemu64', smp=2)
    assert 'rdrand=no rdseed=no' in log and ready_source(log)[0] == 'jitter' and first_init_line(log), log[-3000:]
    m = re.search(r'RANDOM jitter bits=(\d+) ms=(\d+) crng=ready', log); assert m, log[-3000:]
    print(f'    jitter: {m.group(1)} bits credited in {m.group(2)} ms (TCG, no RDRAND)')
    disk.unlink()

@case
def virtio():
    disk = fat_disk('virtio', '0')
    log = boot('virtio', disk, cpu='qemu64', cmdline='random.jitter=off', extra=('-device', 'virtio-rng-pci'))
    assert ready_source(log)[0] == 'virtio-rng' and first_init_line(log) and re.search(r'RANDOM virtio-rng bytes=\d+ crng=ready', log), log[-3000:]
    assert 'PASS PCI MSI-X: virtio-rng' in log   # platform_selftest's MSI-X probe of the same device still works first
    disk.unlink()

@case
def unready():
    disk = fat_disk('unready', 'b')
    log = boot('unready', disk, cpu='qemu64', smp=2, cmdline='random.jitter=off random.irq_credit=off')
    assert ready_source(log)[0] == 'ioctl', log[-3000:]       # nothing else credited: root's RNDADDENTROPY did it
    assert 'RANDOM USER PASS mode=b' in log and 'RANDOM USER PASS mode=B' in log and 'BLOCKED READERS WOKEN' in log
    disk.unlink()

UNREADY = 'random.jitter=off random.irq_credit=off'
@case
def seed_ext4():
    disk = ext4_disk('seed-ext4', '0', seed_bytes(1))
    log = boot('seed-ext4', disk, cpu='qemu64', cmdline=UNREADY)
    assert 'RANDOM seed file loaded: credited crng=ready' in log and ready_source(log)[0] == 'seed-file', log[-3000:]
    assert 'seed file refreshed creditable=1' in log and 'seed file saved creditable=1' in log, log[-3000:]
    data, inode = ext4_read(disk, SEED)
    assert data[:8] == b'NXSEED01' and struct.unpack_from('<II', data, 8) == (1, 512) and data[16:] != bytes([0xA5]) * 512, data[:32]
    assert inode.uid == 0 and inode.mode & 0o777 == 0o600, (inode.uid, oct(inode.mode))
    # the rewritten seed is creditable at the next boot (crash-free cycle)
    log = boot('seed-ext4-2', disk, cpu='qemu64', cmdline=UNREADY)
    assert 'RANDOM seed file loaded: credited crng=ready' in log, log[-3000:]
    disk.unlink()

@case
def seed_ext4_mode():
    disk = ext4_disk('seed-ext4-mode', 'b', seed_bytes(1), seed_mode=0o644)
    log = boot('seed-ext4-mode', disk, cpu='qemu64', cmdline=UNREADY)
    assert 'RANDOM seed file loaded: not root-owned 0600 crng=not-ready' in log and ready_source(log)[0] == 'ioctl', log[-3000:]
    data, inode = ext4_read(disk, SEED)   # repaired to root 0600 and refreshed (creditable after root seeded it)
    assert inode.mode & 0o777 == 0o600 and struct.unpack_from('<I', data, 8)[0] == 1, (oct(inode.mode), data[:16])
    disk.unlink()

@case
def seed_ext4_flag():
    disk = ext4_disk('seed-ext4-flag', 'b', seed_bytes(0))
    log = boot('seed-ext4-flag', disk, cpu='qemu64', cmdline=UNREADY)
    assert 'RANDOM seed file loaded: not creditable crng=not-ready' in log and 'refreshed creditable=0' in log, log[-3000:]
    disk.unlink()

@case
def seed_ext4_off():
    disk = ext4_disk('seed-ext4-off', 'b', seed_bytes(1))
    log = boot('seed-ext4-off', disk, cpu='qemu64', cmdline=UNREADY + ' random.seed_credit=0')
    assert 'RANDOM seed file loaded: random.seed_credit=0 crng=not-ready' in log, log[-3000:]
    disk.unlink()

@case
def seed_fat():   # /var/lib/nexus is root-private on FAT32 (kernel policy): credited like ext4's root 0600 file
    disk = fat_disk('seed-fat', '0', seed_bytes(1))
    log = boot('seed-fat', disk, cpu='qemu64', cmdline=UNREADY)
    assert 'RANDOM seed file loaded: credited crng=ready' in log and ready_source(log)[0] == 'seed-file', log[-3000:]
    assert 'RANDOM SEED PRIVATE' in log, 'uid 1000 could open the seed file'
    data = fat_read(disk, SEED)
    assert data[:8] == b'NXSEED01' and data[16:] != bytes([0xA5]) * 512 and struct.unpack_from('<I', data, 8)[0] == 1, data[:32]
    disk.unlink()

@case
def seed_fat_flag():
    disk = fat_disk('seed-fat-flag', 'b', seed_bytes(0))
    log = boot('seed-fat-flag', disk, cpu='qemu64', cmdline=UNREADY)
    assert 'RANDOM seed file loaded: not creditable crng=not-ready' in log, log[-3000:]
    data = fat_read(disk, SEED)
    assert struct.unpack_from('<I', data, 8)[0] == 1 and data[16:] != bytes([0xA5]) * 512, data[:32]   # saved creditable after root seeded it
    disk.unlink()

@case
def seed_create():   # a new seed only where the state directory exists; any other disk (test campaigns) stays unmodified
    disk = fat_disk('seed-none', '0')
    fatput.main(['fatput', str(disk), 'put', str(OUT / 'random_user.elf'), 'sbin/init'])
    before = hashlib.sha256(disk.read_bytes()).digest()
    log = boot('seed-none', disk, cpu='max')
    assert 'RANDOM seed file' not in log, log[-3000:]
    assert hashlib.sha256(disk.read_bytes()).digest() == before, 'the campaign changed a disk without /var/lib/nexus'
    assert not fat_exists(disk, 'var/lib/nexus'), 'a disk without /var/lib/nexus got a seed file'
    disk.unlink()
    disk = fat_disk('seed-create', '0')
    fatput.main(['fatput', str(disk), 'mkdir', 'var/lib/nexus'])
    log = boot('seed-create', disk, cpu='max')
    assert 'RANDOM seed file created' in log and 'seed file saved creditable=1' in log, log[-3000:]
    data = fat_read(disk, SEED)
    assert data[:8] == b'NXSEED01' and struct.unpack_from('<II', data, 8) == (1, 512), data[:32]
    disk.unlink()

wanted = [c for c in args.only.split(',') if c] or list(cases)
failed = []
for name in wanted:
    print(f'== {name}', flush=True)
    try: cases[name](); print(f'PASS {name}', flush=True)
    except AssertionError as e: failed.append(name); print(f'FAIL {name}: {str(e)[:3000]}', flush=True)
for leftover in WORK.glob('*.img'): leftover.unlink(missing_ok=True)
print(('FAIL random: ' + ','.join(failed)) if failed else f'PASS random: {len(wanted)} cases', flush=True)
sys.exit(1 if failed else 0)
