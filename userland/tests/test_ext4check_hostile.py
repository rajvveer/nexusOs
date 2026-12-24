"""Hostile images for userland/ext4lib.py's Checker (ext4check.py), from host-side fuzzing (tests/fuzz_host_checkers.py,
stab3 wave 3): a damaged directory size or superblock must give errors / ValueError quickly with bounded memory, never
walk or allocate by a header field. Before the fix seed 24 committed tens of GB (one error string per "hole" block of
a directory whose i_size was corrupted) and starved the host.

    python -I userland/tests/test_ext4check_hostile.py [ext4 image (default arch/x86_64/out/apps64-ext4.img)] [work dir]

Every case runs in a child process capped at 1 GiB (a Windows Job Object; on other hosts RLIMIT_AS) and 60 s."""
import importlib.util, shutil, struct, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
base = Path(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith('--') else ROOT / 'arch/x86_64/out/apps64-ext4.img'
work = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(tempfile.mkdtemp(prefix='ext4hostile-'))
def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


def child(image):   # run in the capped child: the checker on one image
    ext4lib = load('h_ext4lib', ROOT / 'userland/ext4lib.py')
    try: errors = ext4lib.Checker(str(image)).run(); print('ERRORS', len(errors)); assert len(errors) <= ext4lib.Checker.MAX_ERRORS + 1
    except ValueError as e: print('VALUEERROR', e)


if len(sys.argv) > 1 and sys.argv[1] == '--child':
    child(sys.argv[2]); sys.exit(0)


def capped(image):
    command = [sys.executable, '-I', str(Path(__file__).resolve()), '--child', str(image)]
    if sys.platform == 'win32':
        import ctypes
        from ctypes import wintypes
        class Basic(ctypes.Structure):
            _fields_ = [('a', ctypes.c_longlong), ('b', ctypes.c_longlong), ('LimitFlags', wintypes.DWORD), ('c', ctypes.c_size_t), ('d', ctypes.c_size_t),
                        ('e', wintypes.DWORD), ('f', ctypes.c_size_t), ('g', wintypes.DWORD), ('h', wintypes.DWORD)]
        class Ext(ctypes.Structure):
            _fields_ = [('basic', Basic), ('io', ctypes.c_ulonglong * 6), ('ProcessMemoryLimit', ctypes.c_size_t), ('j', ctypes.c_size_t), ('k', ctypes.c_size_t), ('l', ctypes.c_size_t)]
        k32 = ctypes.WinDLL('kernel32', use_last_error=True); k32.CreateJobObjectW.restype = wintypes.HANDLE
        job = k32.CreateJobObjectW(None, None); info = Ext(); info.basic.LimitFlags = 0x100 | 0x2000; info.ProcessMemoryLimit = 1 << 30
        assert k32.SetInformationJobObject(wintypes.HANDLE(job), 9, ctypes.byref(info), ctypes.sizeof(info))
        proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        handle = k32.OpenProcess(0x1F0FFF, False, proc.pid); assert k32.AssignProcessToJobObject(wintypes.HANDLE(job), wintypes.HANDLE(handle))
    else:
        import resource
        proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_AS, (1 << 30, 1 << 30)))
    start = time.time(); out, err = proc.communicate(timeout=60)
    return proc.returncode, out, err, time.time() - start


work.mkdir(parents=True, exist_ok=True)
ext4lib = load('h_ext4lib_main', ROOT / 'userland/ext4lib.py')
cases = []
def case(name, edit):
    image = work / (name + '.img'); shutil.copyfile(base, image)
    fs = ext4lib.Ext4(str(image), writable=True); edit(fs); fs.close(); cases.append((name, image))
def huge_dir(fs):   # the root directory claims 2^40 bytes (i.e. ~268 million blocks of holes)
    inode = fs.read_inode(2); inode.size = 1 << 40; fs.write_inode(2, inode)
def superblock(field, value):
    def edit(fs):
        offset = fs.base + 1024 + {'blocks_lo': 0x4, 'blocks_hi': 0x150, 'bpg': 0x20, 'ipg': 0x28, 'journal_inum': 0xE0}[field]
        fs.f.seek(offset); fs.f.write(struct.pack('<I', value))
    return edit
case('dir-size-2^40', huge_dir)
case('blocks-count-2^44', superblock('blocks_hi', 1 << 12))
case('blocks-per-group-0', superblock('bpg', 0))
case('inodes-per-group-2^31', superblock('ipg', 1 << 31))
def extent_overflow(fs):   # fuzz seed 1043: the root's in-inode extent header claims 50 entries (4 fit in 60 bytes)
    inode = fs.read_inode(2); block = bytearray(inode.block); block[2:4] = (50).to_bytes(2, 'little'); block[4:6] = (60).to_bytes(2, 'little')
    inode.block = bytes(block); fs.write_inode(2, inode)
case('extent-header-overflow', extent_overflow)
case('journal-inum-2^31', superblock('journal_inum', 1 << 31))   # fuzz seed 1839: IndexError in inode_loc
failed = 0
for name, image in cases:
    code, out, err, took = capped(image)
    ok = code == 0 and ('ERRORS' in out or 'VALUEERROR' in out) and took < 60
    print(('PASS' if ok else 'FAIL'), name, f'{took:.1f} s', out.strip().splitlines()[-1] if out.strip() else err.strip()[-300:])
    failed += not ok; image.unlink(missing_ok=True)
print('SUMMARY ext4check hostile: %d/%d' % (len(cases) - failed, len(cases)))
sys.exit(1 if failed else 0)
