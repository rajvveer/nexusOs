"""Host-side fuzzing of the NexusOS image checkers (stab3, wave 3): userland/fatfsck.py and ext4lib's Checker
(ext4check.py) on damaged FAT32 and ext4 images. No VM.

    python -I tests/fuzz_host_checkers.py WORK [--minutes 30] [--seed 1] [--only fat,ext4]

Each round corrupts a base image (bit flips, interesting values, zeroed/0xff runs, copied ranges in the metadata area;
the mutation is a pure function of the round's seed, so every finding is reproducible with --replay SEED) and runs:
  fat   fatfsck check (-n), then repair (-a) on the copy, then check again: the second check must be clean (repair
        converges) and nothing may raise anything but the checker's own errors or take more than 60 s
  ext4  ext4lib.Checker (read-only, journal replay in memory): no exception besides ValueError/OSError the library
        raises for unreadable images, no hang
Every worker runs in a Windows Job Object capped at 1 GiB (plus a working-set/commit watchdog), one at a time.
WORK/findings.json lists every finding with its seed, type and traceback; the exit status is 1 when there is one."""
from pathlib import Path
import argparse, importlib.util, json, random, shutil, subprocess, sys, time, traceback

ROOT = Path(__file__).resolve().parents[1]
ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--minutes', type=float, default=30); ap.add_argument('--seed', type=int, default=1)
ap.add_argument('--only', default='fat,ext4'); ap.add_argument('--worker', nargs=3, metavar=('KIND', 'FIRST', 'COUNT'))
ap.add_argument('--replay', type=int)
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


def bases():
    """The build's apps64.img (NexusOS layout: MBR, FAT32 at LBA 32768) and apps64-ext4.img."""
    out = ROOT / 'arch/x86_64/out'; fat, ext4 = WORK / 'base-fat.img', WORK / 'base-ext4.img'
    if not fat.exists(): shutil.copyfile(out / 'apps64.img', fat)
    if not ext4.exists(): shutil.copyfile(out / 'apps64-ext4.img', ext4)
    return fat, ext4


def mutate(data, seed, start):
    r = random.Random(seed); edits = []
    hot = min(len(data) - start, 4 << 20)
    for _ in range(1 + r.randrange(24)):
        at = start + (r.randrange(min(hot, 65536)) if r.random() < 0.4 else r.randrange(hot))
        kind = r.randrange(5)
        if kind == 0: data[at] ^= 1 << r.randrange(8)
        elif kind == 1: data[at] = r.choice((0, 1, 0x7f, 0x80, 0xff, r.randrange(256)))
        elif kind == 2 and at + 4 <= len(data): data[at:at + 4] = r.choice((0, 1, 0xffffffff, 0x0ffffff8, 0x0fffffff, r.randrange(1 << 32))).to_bytes(4, 'little')
        elif kind == 3: n = r.randrange(512); data[at:at + n] = bytes([r.choice((0, 0xff))]) * len(data[at:at + n])
        else:
            src = start + r.randrange(hot); n = r.randrange(512); data[at:at + n] = data[src:src + n][:len(data[at:at + n])]
        edits.append(at)
    return edits


def fat_round(base, seed):
    fatfsck = module('hc_fatfsck', ROOT / 'userland/fatfsck.py')
    data = bytearray(base.read_bytes()); start = 0
    if data[510:512] == b'\x55\xaa' and data[0x1C2] in (0x0B, 0x0C): start = int.from_bytes(data[0x1C6:0x1CA], 'little') * 512
    mutate(data, seed, start)
    image = WORK / f'w-fat-{seed % 4}.img'; image.write_bytes(data)
    try: fatfsck.check(str(image), repair=False)
    except SystemExit as e:
        if 'not repairable here' in str(e): return
        raise AssertionError('fatfsck exited: %s' % e)
    except ValueError as e:   # fatput refuses the boot sector / geometry: fatfsck's operational error (exit 8)
        if 'No valid FAT32 volume' in str(e) or 'FAT32 geometry' in str(e): return
        raise
    try: status, _ = fatfsck.check(str(image), repair=True)
    except SystemExit as e:   # fatfsck refuses a root it cannot rebuild ("not repairable here", its exit 8 path)
        if 'not repairable here' in str(e): return
        raise AssertionError('fatfsck exited: %s' % e)
    again, report = fatfsck.check(str(image), repair=False)
    if again not in (0,) and status in (0, 1):
        raise AssertionError(f'repair did not converge: first repair status {status}, second check {again}')


def ext4_round(base, seed):
    ext4lib = module('hc_ext4lib', ROOT / 'userland/ext4lib.py')
    data = bytearray(base.read_bytes())
    start = 32768 * 512 if data[510:512] == b'\x55\xaa' and data[0x1C2] == 0x83 else 0
    mutate(data, seed, start)
    image = WORK / f'w-ext4-{seed % 4}.img'; image.write_bytes(data)
    try: c = ext4lib.Checker(str(image)); c.run()
    except (ValueError, OSError, EOFError): pass   # the library's own "cannot read this image" errors


EXPECTED = (ValueError, OSError, EOFError)
if args.worker:
    kind, first, count = args.worker[0], int(args.worker[1]), int(args.worker[2])
    fat, ext4 = bases(); out = []
    for seed in range(first, first + count):
        try: (fat_round(fat, seed) if kind == 'fat' else ext4_round(ext4, seed))
        except AssertionError as e: out.append({'seed': seed, 'kind': kind, 'type': 'invariant', 'error': str(e)})
        except EXPECTED if kind == 'ext4' else (): pass
        except Exception as e: out.append({'seed': seed, 'kind': kind, 'type': type(e).__name__, 'error': str(e)[:300], 'trace': traceback.format_exc()[-1500:]})
    print(json.dumps(out)); sys.exit(0)

if args.replay is not None:
    fat, ext4 = bases()
    for kind in args.only.split(','):
        print(kind, 'seed', args.replay); (fat_round(fat, args.replay) if kind == 'fat' else ext4_round(ext4, args.replay))
    sys.exit(0)

# ---- memory cap: every worker runs in a Windows Job Object (1 GiB per process, killed with the job) and a watchdog
# kills it over 1 GiB working set or 2 GiB commit. A checker that allocates from a header field then fails with
# MemoryError inside the worker (reported as a finding) instead of starving the host. One worker at a time.
import ctypes
from ctypes import wintypes
WORKER_MEMORY = 1 << 30


class _IoCounters(ctypes.Structure):
    _fields_ = [(n, ctypes.c_ulonglong) for n in ('r', 'w', 'o', 'rb', 'wb', 'ob')]


class _BasicLimits(ctypes.Structure):
    _fields_ = [('PerProcessUserTimeLimit', ctypes.c_longlong), ('PerJobUserTimeLimit', ctypes.c_longlong), ('LimitFlags', wintypes.DWORD),
                ('MinimumWorkingSetSize', ctypes.c_size_t), ('MaximumWorkingSetSize', ctypes.c_size_t), ('ActiveProcessLimit', wintypes.DWORD),
                ('Affinity', ctypes.c_size_t), ('PriorityClass', wintypes.DWORD), ('SchedulingClass', wintypes.DWORD)]


class _ExtendedLimits(ctypes.Structure):
    _fields_ = [('BasicLimitInformation', _BasicLimits), ('IoInfo', _IoCounters), ('ProcessMemoryLimit', ctypes.c_size_t),
                ('JobMemoryLimit', ctypes.c_size_t), ('PeakProcessMemoryUsed', ctypes.c_size_t), ('PeakJobMemoryUsed', ctypes.c_size_t)]


class _MemoryCounters(ctypes.Structure):
    _fields_ = [('cb', wintypes.DWORD), ('PageFaultCount', wintypes.DWORD)] + [(n, ctypes.c_size_t) for n in (
        'PeakWorkingSetSize', 'WorkingSetSize', 'QuotaPeakPagedPoolUsage', 'QuotaPagedPoolUsage', 'QuotaPeakNonPagedPoolUsage',
        'QuotaNonPagedPoolUsage', 'PagefileUsage', 'PeakPagefileUsage')]


def _job():
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateJobObjectW.restype = wintypes.HANDLE
    job = k32.CreateJobObjectW(None, None)
    if not job: raise OSError(ctypes.get_last_error(), 'CreateJobObjectW')
    info = _ExtendedLimits(); info.BasicLimitInformation.LimitFlags = 0x100 | 0x2000   # PROCESS_MEMORY | KILL_ON_JOB_CLOSE
    info.ProcessMemoryLimit = WORKER_MEMORY
    if not k32.SetInformationJobObject(wintypes.HANDLE(job), 9, ctypes.byref(info), ctypes.sizeof(info)):   # ExtendedLimitInformation
        raise OSError(ctypes.get_last_error(), 'SetInformationJobObject')
    return k32, job


def run_capped(command, timeout):
    """subprocess.run(capture_output, text) for a worker, inside the memory-capped job, with the watchdog."""
    k32, job = _job()
    psapi = ctypes.WinDLL('psapi', use_last_error=True)
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    handle = k32.OpenProcess(0x1F0FFF, False, proc.pid)
    if not handle or not k32.AssignProcessToJobObject(wintypes.HANDLE(job), wintypes.HANDLE(handle)):
        proc.kill(); proc.wait(); raise OSError(ctypes.get_last_error(), 'AssignProcessToJobObject')
    import threading
    killed = []
    def watch():
        while proc.poll() is None:
            c = _MemoryCounters(); c.cb = ctypes.sizeof(c)
            if psapi.GetProcessMemoryInfo(wintypes.HANDLE(handle), ctypes.byref(c), c.cb) and (c.WorkingSetSize > (1 << 30) or c.PagefileUsage > (2 << 30)):
                killed.append(c.PagefileUsage); proc.kill(); return
            time.sleep(0.5)
    threading.Thread(target=watch, daemon=True).start()
    try: out, err = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill(); proc.communicate(); k32.CloseHandle(wintypes.HANDLE(handle)); k32.CloseHandle(wintypes.HANDLE(job)); raise
    k32.CloseHandle(wintypes.HANDLE(handle)); k32.CloseHandle(wintypes.HANDLE(job))
    if killed: err = (err or '') + f'\nwatchdog: killed at {killed[0] >> 20} MiB commit'
    return subprocess.CompletedProcess(command, proc.returncode, out, err)


bases(); findings = []; execs = {'fat': 0, 'ext4': 0}; deadline = time.time() + args.minutes * 60; seed = args.seed; batch = 20
while time.time() < deadline:
    for kind in args.only.split(','):
        command = [sys.executable, '-I', str(Path(__file__).resolve()), str(WORK), '--worker', kind, str(seed), str(batch)]
        try:
            p = run_capped(command, 60 * batch)
            for f in json.loads(p.stdout.strip().splitlines()[-1]) if p.stdout.strip() else []: findings.append(f)
            if p.returncode:   # a crash or the memory cap: find the seed(s)
                for s in range(seed, seed + batch):
                    q = run_capped([*command[:-4], '--worker', kind, str(s), '1'], 120)
                    if q.returncode: findings.append({'seed': s, 'kind': kind, 'type': 'worker-exit', 'error': (q.stderr or '')[-500:]})
                    elif q.stdout.strip(): findings += [f for f in json.loads(q.stdout.strip().splitlines()[-1]) if f not in findings]
        except subprocess.TimeoutExpired:
            for s in range(seed, seed + batch):   # find the hanging seed
                try: run_capped([*command[:-4], '--worker', kind, str(s), '1'], 120)
                except subprocess.TimeoutExpired: findings.append({'seed': s, 'kind': kind, 'type': 'hang', 'error': 'no result within 120 s'})
        execs[kind] += batch
    seed += batch
    (WORK / 'findings.json').write_text(json.dumps({'execs': execs, 'next_seed': seed, 'findings': findings}, indent=1))
for name in WORK.glob('w-*.img'): name.unlink()
kinds = {}
for f in findings: kinds.setdefault((f['kind'], f['type'], f['error'][:80]), []).append(f['seed'])
print(f'SUMMARY host checkers: execs={execs} findings={len(findings)} distinct={len(kinds)}')
for (kind, typ, error), seeds in sorted(kinds.items(), key=lambda kv: -len(kv[1])): print(f'  {len(seeds):5d} {kind} {typ}: {error} (seeds {seeds[:5]})')
sys.exit(1 if findings else 0)
