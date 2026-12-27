"""Kernel fuzzing campaigns (stab3, wave 3): trinity, NexusOS-specific structured fuzzing, damaged filesystem images.

    python -I tests/test_x64_fuzz.py WORK --mode trinity|struct|fsimg|ext4root [--hours H] [--run-seconds S] [--smp N]
           [--uid 0|1000] [--children N] [--seed N] [--kernel debug|release] [--accel whpx|tcg] [--trinity DIR]

Each boot runs arch/x86_64/fuzz_user.c as /sbin/init of an apps64.img copy (fuzz.conf from the options) for
--run-seconds, then the next boot continues with the next seed until --hours are over. Every boot's serial log is
kept in WORK/logs (only the report lines when it is big); WORK/summary.json has the totals (boots, execs, seconds)
and every finding with its signature (first report line, addresses masked) and the logs it appeared in.
Findings: a panic or uncontained exception, KERNEL_FAULT in kernel mode, a kguard oops, "[64] KDEBUG BUG", KMEMLEAK
unreferenced objects, WATCHDOG reports, "FUZZ HANG", a boot that does not finish (hang).
  trinity  /usr/bin/trinity from Debian trixie (arch/x86_64/fuzz-lock.json; --trinity DIR = the extracted package, default
           the pinned .deb in NEXUS_FUZZ_CACHE extracted on first use) as --uid (root runs exclude kill/reboot-like calls)
  struct   netlink (route, nftables batches, genl), device ioctls, SCM_RIGHTS, ptrace, seccomp/cBPF/Landlock
  fsimg    damaged vfat (MBR + GPT), ISO 9660, exFAT (made in the guest by Debian's mkfs.exfat) and LUKS2-header
           images through loop devices with partition scan, mounted, walked, written
  ext4root a damaged ext4 root volume per boot (metadata corruption), walked by init
The debug kernel (--kernel debug, default) is out/nexus64-debug.img (build.py build --debug)."""
from pathlib import Path
import argparse, hashlib, importlib.util, io, json, random, re, shutil, subprocess, sys, tarfile, time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests')); import nexus_paths  # noqa: E402
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path, nargs='?', default=nexus_paths.runs('native64-fuzz'))
ap.add_argument('--mode', default='struct', choices=('trinity', 'struct', 'fsimg', 'ext4root'))
ap.add_argument('--hours', type=float, default=0.1)
ap.add_argument('--run-seconds', type=int, default=600)
ap.add_argument('--smp', type=int, default=2)
ap.add_argument('--uid', type=int, default=1000)
ap.add_argument('--children', type=int, default=4)
ap.add_argument('--seed', type=int, default=1)
ap.add_argument('--kernel', default='debug', choices=('debug', 'release'))
ap.add_argument('--accel', default='whpx', choices=('whpx', 'tcg'))
ap.add_argument('--memory', default='2048')
ap.add_argument('--trinity', type=Path, default=None)
ap.add_argument('--args', default='', help='extra trinity arguments')
opts = ap.parse_args()
WORK = opts.work.resolve(); (WORK / 'logs').mkdir(parents=True, exist_ok=True)
LOCK = json.loads((ROOT / 'arch/x86_64/fuzz-lock.json').read_text())
def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m
fatput = module('fuzz_fatput', ROOT / 'userland/fatput.py')
IMAGE = OUT / ('nexus64-debug.img' if opts.kernel == 'debug' else 'nexus64.img')
if not IMAGE.exists(): raise SystemExit(f'{IMAGE} missing (python -I arch/x86_64/build.py build{" --debug" if opts.kernel == "debug" else ""})')
ROOT_EXCLUDES = '-x kill -x tkill -x tgkill -x rt_sigqueueinfo -x rt_tgsigqueueinfo -x pidfd_send_signal -x reboot -x kexec_load ' \
                '-x kexec_file_load -x init_module -x finit_module -x delete_module -x swapoff -x swapon -x umount2 -x pivot_root'
REPORT = re.compile(r'(\[64\] (KERNEL_FAULT .*|FAIL: .*|kguard: killed.*|KDEBUG BUG: .*|KMEMLEAK unreferenced object.*|WATCHDOG: (BUG|INFO): .*)|FUZZ HANG .*)')   # FUZZ CHILD (a fuzz process killed by a signal) is information, not a kernel finding


def deb_members(path):
    data = Path(path).read_bytes(); assert data[:8] == b'!<arch>\n'; at = 8; members = {}
    while at < len(data):
        name = data[at:at + 16].decode().strip().rstrip('/'); size = int(data[at + 48:at + 58]); members[name] = data[at + 60:at + 60 + size]
        at += 60 + size + (size & 1)
    payload = next(v for k, v in members.items() if k.startswith('data.tar'))
    return tarfile.open(fileobj=io.BytesIO(payload))


def pinned(name):
    """A pinned .deb from the fuzz lock: the cache copy, downloaded from deb.debian.org when missing, size + SHA-256 checked."""
    entry = LOCK['packages'][name]; cache = nexus_paths.cache('fuzz'); cache.mkdir(parents=True, exist_ok=True)
    target = cache / Path(entry['url']).name
    if not target.exists():
        import urllib.request
        data = urllib.request.urlopen(urllib.request.Request(entry['url'], headers={'User-Agent': 'nexus-test-fetch'}), timeout=120).read()
        if len(data) != entry['size'] or hashlib.sha256(data).hexdigest() != entry['sha256']: raise SystemExit('checksum mismatch: ' + entry['url'])
        target.write_bytes(data)
    data = target.read_bytes()
    if len(data) != entry['size'] or hashlib.sha256(data).hexdigest() != entry['sha256']: raise SystemExit('checksum mismatch: ' + str(target))
    return target


def extract(name, members, dest):
    tar = deb_members(pinned(name)); dest.mkdir(parents=True, exist_ok=True); got = {}
    for m in tar.getmembers():
        if m.isfile() and m.name.lstrip('./') in members:
            out = dest / Path(m.name).name; out.write_bytes(tar.extractfile(m).read()); got[m.name.lstrip('./')] = out
    return got


def base_images(folder):
    """Host-made images for fsimg: MBR + GPT vfat with files, the build's ISO, a LUKS2 header image."""
    folder.mkdir(parents=True, exist_ok=True)
    plain = folder / 'vfat-plain.img'   # fatput formats a blank file as a partitionless FAT32 volume
    if not plain.exists():
        with plain.open('wb') as f: f.truncate(12 << 20)   # stab3 r2: 12 MiB (fatput needs >= 10 MiB); images are staged while they fit
        (WORK / 'f1.txt').write_bytes(b'hello fuzz\n' * 300); (WORK / 'f2.bin').write_bytes(bytes(range(256)) * 64)
        fatput.main(['fatput', str(plain), 'mkdir', 'dir/sub/deeper', 'put', str(WORK / 'f1.txt'), 'dir/A long file name with spaces.txt',
                     'put', str(WORK / 'f2.bin'), 'dir/sub/data.bin', 'put', str(WORK / 'f1.txt'), 'top.txt'])
    mbr = folder / 'mbr-vfat.img'   # the same volume behind an MBR (one type 0x0C partition at LBA 2048)
    if not mbr.exists():
        volume = plain.read_bytes(); table = bytearray(512)
        table[446 + 4] = 0x0C; table[446 + 8:446 + 12] = (2048).to_bytes(4, 'little'); table[446 + 12:446 + 16] = (len(volume) // 512).to_bytes(4, 'little')
        table[510:512] = b'\x55\xaa'; mbr.write_bytes(bytes(table) + bytes(2047 * 512) + volume)
    gpt = folder / 'gpt-vfat.img'
    if not gpt.exists(): subprocess.run([sys.executable, '-I', str(ROOT / 'userland/gptwrap.py'), str(plain), str(gpt), '--type', 'basic'], check=True, capture_output=True)
    iso = folder / 'iso-nexus.iso'
    if not iso.exists() and (OUT / 'nexus64.iso').exists(): shutil.copyfile(OUT / 'nexus64.iso', iso)
    luks = folder / 'luks-header.img'
    if not luks.exists():
        header = bytearray(4096); header[0:6] = b'LUKS\xba\xbe'; header[6:8] = (2).to_bytes(2, 'big'); header[8:16] = (16384).to_bytes(8, 'big')
        header[24:24 + 6] = b'fuzzlb'; header[72:78] = b'sha256'; header[168:168 + 36] = b'2f3c9d3e-0000-4000-8000-1234567890ab'
        js = json.dumps({'keyslots': {'0': {'type': 'luks2', 'key_size': 64, 'area': {'type': 'raw', 'offset': '32768', 'size': '258048'}}},
                         'segments': {'0': {'type': 'crypt', 'offset': '16777216', 'size': 'dynamic', 'iv_tweak': '0', 'encryption': 'aes-xts-plain64', 'sector_size': 512}},
                         'digests': {}, 'config': {'json_size': '12288', 'keyslots_size': '16744448'}}).encode()
        data = bytes(header) + js + bytes(12288 - len(js)); luks.write_bytes(data + bytes((1 << 20) - len(data)))
    return folder


def make_disk(run, seed):
    disk = WORK / f'disk-{run}.img'
    if opts.mode == 'ext4root':
        fat = WORK / f'disk-{run}-fat.img'; shutil.copyfile(OUT / 'apps64.img', fat)
        conf = WORK / 'fuzz.conf'; conf.write_bytes(f'mode=walk\nseconds={opts.run_seconds}\nuid=0\nseed={seed}\n'.encode())   # stab3 r2: LF, see below
        (WORK / 'one').write_bytes(b'1')
        fatput.main(['fatput', str(fat), 'put', str(OUT / 'fuzz_user.elf'), 'sbin/init', 'put', str(conf), 'nexus/fuzz.conf', 'put', str(WORK / 'one'), 'nexus/init-as-root'])
        fat2ext4 = module('fuzz_fat2ext4', ROOT / 'userland/fat2ext4.py'); disk.unlink(missing_ok=True)
        fat2ext4.convert(str(fat), str(disk)); fat.unlink()
        damage_ext4(disk, seed); return disk
    shutil.copyfile(OUT / 'apps64.img', disk)
    conf = WORK / 'fuzz.conf'
    # stab3 r2: LF line ends - write_text gave CRLF on Windows, fuzz_user read "trinity\r" and every mode fell back to struct
    conf.write_bytes((f'mode={opts.mode}\nseconds={opts.run_seconds}\nuid={opts.uid}\nchildren={opts.children}\nseed={seed}\n'
                      f'args={opts.args + (" " + ROOT_EXCLUDES if opts.uid == 0 and opts.mode == "trinity" else "")}\nimages=/fuzz-images\n').encode())
    (WORK / 'one').write_bytes(b'1')   # init (the fuzz driver) runs as root; it drops to --uid for the fuzzing itself
    puts = ['put', str(OUT / 'fuzz_user.elf'), 'sbin/init', 'put', str(conf), 'nexus/fuzz.conf', 'put', str(WORK / 'one'), 'nexus/init-as-root']
    if opts.mode == 'trinity':
        trinity = opts.trinity / 'usr/bin/trinity' if opts.trinity else extract('trinity', {'usr/bin/trinity'}, WORK / 'pkg')['usr/bin/trinity']
        puts += ['put', str(trinity), 'usr/bin/trinity']
    if opts.mode == 'fsimg':
        folder = base_images(WORK / 'images')
        tools = extract('exfatprogs', {'usr/sbin/mkfs.exfat', 'usr/sbin/fsck.exfat'}, WORK / 'pkg')
        for name, path in tools.items(): puts += ['put', str(path), name]
    fatput.main(['fatput', str(disk), *puts])
    if opts.mode == 'fsimg':   # stab3 r2: the apps64.img copy has ~37 MiB free: stage the images one by one while they fit
        order = ['mbr-vfat.img', 'gpt-vfat.img', 'luks-header.img', 'iso-nexus.iso', 'vfat-plain.img']
        for name in order + sorted(n.name for n in folder.iterdir() if n.name not in order):
            if not (folder / name).exists(): continue
            try: fatput.main(['fatput', str(disk), 'put', str(folder / name), 'fuzz-images/' + name])
            except SystemExit as e: print(f'  fsimg: {name} skipped ({e})', flush=True)
    return disk


def damage_ext4(disk, seed):
    """Corrupt ext4 metadata: superblock fields, group descriptors, inode table and directory blocks near the start."""
    rnd = random.Random(seed); data = bytearray(disk.read_bytes())
    start = 32768 * 512 if data[510:512] == b'\x55\xaa' and data[0x1C2] == 0x83 else 0
    for _ in range(1 + rnd.randrange(12)):
        at = start + (1024 + rnd.randrange(1024) if rnd.random() < 0.3 else rnd.randrange(4 << 20))
        if at < len(data): data[at] = rnd.randrange(256) if rnd.random() < 0.5 else data[at] ^ (1 << rnd.randrange(8))
    # stab3 r2: a valid superblock checksum (metadata_csum) for most boots, so the damaged fields get past the
    # superblock check into the driver (a wrong checksum only tests the refusal: root not mounted, boot ends)
    if rnd.random() < 0.8:
        ext4lib = module('fuzz_ext4lib', ROOT / 'userland/ext4lib.py')
        sb = start + 1024; data[sb + 0x3FC:sb + 0x400] = (ext4lib.crc32c(0xFFFFFFFF, bytes(data[sb:sb + 0x3FC]))).to_bytes(4, 'little')
    disk.write_bytes(bytes(data))


def boot(run, disk):
    serial = WORK / f'serial-{run}.log'; serial.unlink(missing_ok=True)
    accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+smep,+smap,+ssse3,+sse4.1,+sse4.2,+popcnt,+xsave'] if opts.accel == 'whpx' else ['-cpu', 'max']
    command = [QEMU, '-machine', 'q35', *accel, '-m', opts.memory, '-smp', str(opts.smp),
               '-drive', f'file={IMAGE},format=raw,if=floppy,readonly=on',
               '-drive', f'if=none,id=root,file={disk},format=raw', '-device', 'nvme,serial=fuzz,drive=root',
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-nic', 'none',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
               '-fw_cfg', 'name=opt/nexus/cmdline,string=quiet']
    started = time.monotonic(); p = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    try: nexus_paths.unthrottle(p.pid)
    except Exception: pass
    hung = False
    try: p.wait(timeout=opts.run_seconds + 300)
    except subprocess.TimeoutExpired: hung = True; p.kill(); p.wait()
    return p.returncode, hung, serial, time.monotonic() - started


def reduced(text):
    """stab3 r2: a big serial log kept small - the report and FUZZ lines plus the 40 lines after each fault, oops, KDEBUG,
    watchdog or ownership report (their backtraces and site lists were cut away before)."""
    lines = text.splitlines(); keep = set()
    for i, l in enumerate(lines):
        if REPORT.search(l) or 'FUZZ' in l: keep.add(i)
        if any(k in l for k in ('KERNEL_FAULT', 'CRASHLOG oops', 'KDEBUG BUG', 'WATCHDOG: ', 'OWNERSHIP', 'pages allocated since', '[64] FAIL')):
            keep.update(range(max(0, i - 5), min(len(lines), i + 40)))
    return '\n'.join(lines[i] for i in sorted(keep))


def signature(line):
    line = re.sub(r'0x[0-9A-Fa-f]{6,}', 'ADDR', line); line = re.sub(r'pid=\S+|tid=\S+|CPU#\d+|age \d+s|\d+s!', '', line)
    return re.sub(r'\s+', ' ', line).strip()[:200]


summary_path = WORK / 'summary.json'
summary = json.loads(summary_path.read_text()) if summary_path.exists() else {'boots': 0, 'seconds': 0, 'execs': 0, 'findings': {}}
deadline = time.monotonic() + opts.hours * 3600; run = summary['boots']; seed = opts.seed + run
while time.monotonic() < deadline:
    disk = make_disk(run, seed)
    code, hung, serial, took = boot(run, disk)
    text = serial.read_text(errors='replace') if serial.exists() else ''
    execs = max([int(x) for x in re.findall(r'execs=(\d+)', text)] + [0])
    iterations = max([int(x) for x in re.findall(r'(\d+) iterations', text)] + [0])
    summary['boots'] += 1; summary['seconds'] += took; summary['execs'] += max(execs, iterations)
    found = []
    if hung: found.append('HANG: the boot did not finish (no FUZZ DONE within run + 300 s)')
    rejected = opts.mode == 'ext4root' and '[64] FAIL: native ATA/FAT32 mount' in text and 'KERNEL_FAULT' not in text and 'KDEBUG BUG' not in text
    if rejected: summary['rejected'] = summary.get('rejected', 0) + 1   # stab3 r2: the damaged root was refused (correct), not a crash
    elif code not in (33, None) and not hung: found.append(f'EXIT code {code} (37 = kernel panic)')
    for m in REPORT.finditer(text):
        line = m.group(0)
        if 'KERNEL_FAULT' in line and 'vector=0x000000000000000E' in line and 'rip=0x0000' in line: continue   # a user address (tolerated by kguard below)
        if rejected and '[64] FAIL' in line: continue   # stab3 r2: the refused root's boot-policy FAIL line
        found.append(line)
    if not found and not max(execs, iterations) and not hung and summary.get('noexec_logs', 0) < 2:   # stab3 r2: keep why a boot
        summary['noexec_logs'] = summary.get('noexec_logs', 0) + 1                                   # did no work (trinity as root)
        (WORK / 'logs' / f'serial-{run}-noexec.log').write_text(text[-200000:], errors='replace')
    if found:
        keep = WORK / 'logs' / f'serial-{run}.log'
        keep.write_text(text if len(text) < (8 << 20) else reduced(text), errors='replace')
        for line in found:
            entry = summary['findings'].setdefault(signature(line), {'count': 0, 'logs': [], 'example': line[:300]})
            entry['count'] += 1
            if keep.name not in entry['logs'] and len(entry['logs']) < 20: entry['logs'].append(keep.name)
    print(f'run {run} seed {seed}: exit {code}{" HANG" if hung else ""} {took:.0f} s execs {max(execs, iterations)} findings {len(found)}', flush=True)
    for line in found[:8]: print('    ', line[:220], flush=True)
    serial.unlink(missing_ok=True); disk.unlink(missing_ok=True)
    summary_path.write_text(json.dumps(summary, indent=1)); run += 1; seed += 1
print(f'SUMMARY fuzz {opts.mode}: boots={summary["boots"]} hours={summary["seconds"] / 3600:.2f} execs={summary["execs"]} '
      f'distinct findings={len(summary["findings"])}' + (f' rejected roots={summary["rejected"]}' if summary.get('rejected') else ''))
for sig, entry in sorted(summary['findings'].items(), key=lambda kv: -kv[1]['count']):
    print(f'  {entry["count"]:5d}  {sig}')
sys.exit(1 if summary['findings'] else 0)
