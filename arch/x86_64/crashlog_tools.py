"""Persistent crash log on a NexusOS disk image (kernel side: arch/x86_64/crashlog.c).

    python -I arch/x86_64/crashlog_tools.py enable DISK.img    # create /nexus/crash/pstore.bin (128 KiB) - opt in
    python -I arch/x86_64/crashlog_tools.py status DISK.img    # enabled? a pending panic record? archived reports
    python -I arch/x86_64/crashlog_tools.py read DISK.img      # print the pending panic record (a system that no longer boots)

The kernel keeps the crash log only on disks that have /nexus/crash (installers and the publish step run `enable`;
test disks without it are never written): at boot it maps /nexus/crash/pstore.bin to sectors, a panic writes its report
there with polled I/O, and the next boot archives it as crash-*.txt in /var/log/nexus-crash (ext4 roots with /var/log)
or /nexus/crash and names it in LATEST. FAT32 (MBR, the NexusOS desktop layout) and ext4 (whole disk or MBR type 0x83
partition) images; the image is edited in place and only when needed."""
from pathlib import Path
import importlib.util, struct, sys, time, zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PSTORE = 128 * 1024


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


def is_ext4(disk):
    ext4lib = module('ct_ext4lib', ROOT / 'userland/ext4lib.py')
    try: ext4lib.Ext4(str(disk)).close(); return True
    except (ValueError, OSError): return False


def read_file(disk, path):
    """Bytes of a file on the image, or None."""
    if is_ext4(disk):
        ext4lib = module('ct_ext4lib', ROOT / 'userland/ext4lib.py'); fs = ext4lib.Ext4(str(disk))
        try:
            ino = fs.lookup(path); return None if ino is None else fs.read_file(fs.read_inode(ino))
        finally: fs.close()
    fatput = module('ct_fatput', ROOT / 'userland/fatput.py'); v = fatput.Fat32(str(disk), readonly=True)
    parts = [p for p in path.split('/') if p]
    try: c = v.lookup_dir(parts[:-1])
    except (Exception, SystemExit): return None   # fatput reports a missing directory with SystemExit
    for e in v.named_entries(c):
        if e[0] == parts[-1]:
            raw = e[3]; first = struct.unpack_from('<H', raw, 20)[0] << 16 | struct.unpack_from('<H', raw, 26)[0]; size = struct.unpack_from('<I', raw, 28)[0]
            return v.read_chain(first, size)[:size]
    return None


def list_dir(disk, path):
    if is_ext4(disk):
        ext4lib = module('ct_ext4lib', ROOT / 'userland/ext4lib.py'); fs = ext4lib.Ext4(str(disk))
        try:
            ino = fs.lookup(path)
            return [] if ino is None else [n.decode() for n, _, _ in fs.dir_entries(ino, fs.read_inode(ino)) if n not in (b'.', b'..')]
        finally: fs.close()
    fatput = module('ct_fatput', ROOT / 'userland/fatput.py'); v = fatput.Fat32(str(disk), readonly=True)
    try: c = v.lookup_dir([p for p in path.split('/') if p])
    except (Exception, SystemExit): return []
    return [e[0] for e in v.named_entries(c) if e[0] not in ('.', '..')]


def enable(disk):
    if read_file(disk, '/nexus/crash/pstore.bin') is not None: print('crash log already enabled on', disk); return 0
    if is_ext4(disk):
        ext4lib = module('ct_ext4lib', ROOT / 'userland/ext4lib.py'); fs = ext4lib.Writer(str(disk))
        try: fs.put_bytes(bytes(PSTORE), 'nexus/crash/pstore.bin', mode=0o600)
        finally: fs.close()
    else:
        fatput = module('ct_fatput', ROOT / 'userland/fatput.py')
        zero = Path(disk).with_name('.pstore-%d.bin' % id(disk)); zero.write_bytes(bytes(PSTORE))
        try: fatput.main(['fatput', str(disk), 'mkdir', 'nexus/crash', 'put', str(zero), 'nexus/crash/pstore.bin'])
        finally: zero.unlink(missing_ok=True)
    print('crash log enabled: /nexus/crash/pstore.bin on', disk); return 0


def record(disk):
    data = read_file(disk, '/nexus/crash/pstore.bin')
    if data is None: return None, 'not enabled (no /nexus/crash/pstore.bin)'
    if len(data) < 512 or data[:8] != b'NXPSTOR1': return None, 'no record'
    version, state, sequence, realtime, uptime, length, crc = struct.unpack_from('<IIQQQII', data, 8)
    kind = data[48:64].split(b'\0')[0].decode(errors='replace'); reason = data[64:192].split(b'\0')[0].decode(errors='replace')
    text = data[512:512 + length]
    if state == 0: return {'kind': '', 'reason': '', 'realtime': realtime, 'uptime_s': 0, 'pending': False, 'armed': True, 'text': ''}, None   # a boot's header, no record
    ok = state == 1 and length <= PSTORE - 512 and (zlib.crc32(text) & 0xFFFFFFFF) == crc
    return {'kind': kind, 'reason': reason, 'realtime': realtime, 'uptime_s': uptime // 10**9, 'pending': ok, 'text': text.decode(errors='replace')}, None


def main(argv):
    if len(argv) != 2 or argv[0] not in ('enable', 'status', 'read'): print(__doc__); return 2
    disk = Path(argv[1])
    if argv[0] == 'enable': return enable(disk)
    rec, why = record(disk)
    if argv[0] == 'read':
        if not rec or not rec['pending']: print('no pending crash record:', why or 'the last one was archived'); return 1
        print(rec['text']); return 0
    print('crash log:', 'enabled' if why is None or why == 'no record' else why)
    if rec and rec.get('armed'): print('record: none (armed by a boot at %s)' % time.strftime('%Y-%m-%d %H:%M:%S UTC', time.gmtime(rec['realtime'])))
    elif rec: print('record: %s "%s" uptime %d s, %s' % (rec['kind'], rec['reason'], rec['uptime_s'], 'PENDING (not archived yet)' if rec['pending'] else 'archived'))
    for folder in ('/var/log/nexus-crash', '/nexus/crash'):
        names = sorted(n for n in list_dir(disk, folder) if n.endswith('.txt') or n == 'LATEST')
        if names: print(folder + ':', ', '.join(names[-20:]))
    latest = read_file(disk, '/var/log/nexus-crash/LATEST') or read_file(disk, '/nexus/crash/LATEST')
    if latest: print('LATEST:', latest.decode(errors='replace').strip())
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
