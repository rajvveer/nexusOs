"""Stability features (stab3, wave 3): persistent crash log, user crash reports + core files, lockup watchdog,
nexus-bugreport, and the debug kernel's checks (kdebug.h). /bin/stab64 (arch/x86_64/stab_user.c) is booted as /sbin/init
of an apps64.img copy; its modes come from /nexus/stab-mode, kernel triggers from the `stab.probe` boot option.

    python -I tests/test_x64_stab.py WORK [--only release,watchdog,panic,ext4,debug] [--smp 1,2] [--accel tcg|whpx]

  release   no stab.probe: probes refused (ENOSYS); stab.probe: user crash report (SIGSEGV, RLIMIT_CORE 0) + ELF core
            file with WCOREDUMP (SIGABRT, RLIMIT_CORE unlimited: NT_PRSTATUS pid, the child's memory in a PT_LOAD), a
            kernel oops (kguard kill) archived by watchdogd, nexus-bugreport's tar archive
  watchdog  watchdog_thresh=3 hung_task_timeout_secs=5: 8 s in the kernel -> "soft lockup" report (+ file), 25 s in
            uninterruptible sleep -> "blocked for more than 5 seconds" report (+ file)
  panic     a kernel panic on IDE, AHCI and NVMe roots: the record is written to /nexus/crash/pstore.bin at panic time
            (polled I/O), the next boot archives it (crash-*.txt + LATEST) and clears it (a third boot finds nothing);
            a pstore.bin whose header was rewritten since boot (deleted/moved: sectors reused) is not written at all
  ext4      the same panic + user report on an ext4 root with /var/log: archived under /var/log/nexus-crash, in directories
            and files of root's whatever the first boot left there (a directory of uid 1000, a link named LATEST)
  debug     the debug kernel (out/nexus64-debug.img, `build.py build --debug`): lockdep inversion, slab redzone / double
            free / use-after-free, page use-after-free write, sleeping with a spinlock held, kmemleak, page double free
            (panic) - each must produce its "[64] KDEBUG BUG: ..." report
Fails on any unexpected "[64] FAIL", KERNEL_FAULT outside the oops probe, or a missing report."""
from pathlib import Path
import importlib.util, shutil, subprocess, sys, time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests')); import nexus_paths  # noqa: E402
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
args = sys.argv[1:]
def option(name, default):
    if name in args: i = args.index(name); value = args[i + 1]; del args[i:i + 2]; return value
    return default
ONLY = set(option('--only', 'release,watchdog,panic,ext4,debug').split(','))
SMPS = [int(x) for x in option('--smp', '1,2').split(',')]
ACCEL = option('--accel', 'tcg')
WORK = Path(args[0]).resolve() if args else nexus_paths.runs('native64-stab')
WORK.mkdir(parents=True, exist_ok=True)
def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m
fatput = module('stab_fatput', ROOT / 'userland/fatput.py')
crashlog_tools = module('stab_crashlog_tools', ROOT / 'arch/x86_64/crashlog_tools.py')
results = []


def check(ok, what, log=''):
    results.append((ok, what)); print(('PASS ' if ok else 'FAIL ') + what, flush=True)
    if not ok and log: print('\n'.join('    ' + l for l in log.splitlines()[-60:]))


def make_disk(name, mode, ext4=False, crashlog=True):
    fat = WORK / (name + '-fat.img'); shutil.copyfile(OUT / 'apps64.img', fat)
    (WORK / 'mode').write_text(mode); (WORK / 'one').write_bytes(b'1')
    fatput.main(['fatput', str(fat), 'put', str(OUT / 'stab_user.elf'), 'sbin/init', 'put', str(WORK / 'mode'), 'nexus/stab-mode',
                 'put', str(WORK / 'one'), 'nexus/init-as-root'] + (['mkdir', 'var/log'] if ext4 else []))
    if crashlog: assert crashlog_tools.enable(fat) == 0   # opt in: /nexus/crash/pstore.bin (arch/x86_64/crashlog_tools.py)
    if not ext4: return fat
    fat2ext4 = module('stab_fat2ext4', ROOT / 'userland/fat2ext4.py')
    disk = WORK / (name + '-ext4.img'); disk.unlink(missing_ok=True)
    fat2ext4.convert(str(fat), str(disk)); fat.unlink()
    return disk


def set_mode(disk, mode):
    (WORK / 'mode').write_text(mode); fatput.main(['fatput', str(disk), 'put', str(WORK / 'mode'), 'nexus/stab-mode'])


def boot(tag, disk, cmdline, smp, bus='ide', image=None, timeout=300):
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    machine = ['-machine', 'q35'] if bus in ('nvme', 'ahci') else []
    drive = {'ide': ['-drive', f'file={disk},format=raw,if=ide'],
             'ahci': ['-drive', f'if=none,id=root,file={disk},format=raw', '-device', 'ich9-ahci,id=ahci', '-device', 'ide-hd,drive=root,bus=ahci.0'],
             'nvme': ['-drive', f'if=none,id=root,file={disk},format=raw', '-device', 'nvme,serial=stab,drive=root']}[bus]
    accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+smep,+smap'] if ACCEL == 'whpx' else ['-cpu', 'max']
    command = [QEMU, *machine, *accel, '-m', '1024', '-smp', str(smp),
               '-drive', f'file={image or OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', *drive,
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
               '-fw_cfg', 'name=opt/nexus/cmdline,string=' + cmdline]
    p = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try: p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired: p.kill(); p.communicate()
    log = serial.read_text(errors='replace') if serial.exists() else ''
    return p.returncode, log


def stab_lines(log): return [l for l in log.splitlines() if 'STAB ' in l or 'CRASHLOG' in l or 'WATCHDOG' in l or 'KDEBUG BUG' in l]


def clean(*disks):
    for d in disks: Path(d).unlink(missing_ok=True)


for smp in SMPS:
    if 'release' in ONLY:
        plain = make_disk(f'plain{smp}', 'probe-off', crashlog=False)   # no /nexus/crash: the crash log never writes the disk
        before = plain.read_bytes(); code, log = boot(f'plain{smp}', plain, 'quiet', smp)
        check(code == 33 and 'CRASHLOG off: no /nexus/crash' in log and plain.read_bytes() == before,
              f'smp{smp} release: a disk without /nexus/crash is left unchanged', log)
        clean(plain)
        disk = make_disk(f'rel{smp}', 'probe-off')
        code, log = boot(f'rel{smp}-off', disk, 'quiet', smp)
        check(code == 33 and 'STAB PASS probe-off' in log and 'STAB DONE failures=0' in log and '[64] CRASHLOG ready' in log,
              f'smp{smp} release: probes refused without stab.probe; crash log ready', log)
        set_mode(disk, 'user,oops,bugreport,sysrq')
        code, log = boot(f'rel{smp}', disk, 'stab.probe', smp)
        for l in stab_lines(log): print('   ', l)
        ok = code == 33 and 'STAB DONE failures=0' in log and all(f'STAB PASS {m}' in log for m in ('user-segv', 'user-core', 'core-existing', 'core-symlink', 'core-limit', 'oops', 'oops-taint', 'bugreport', 'sysrq')) and '[64] SYSRQ show tasks' in log and '[64] TASK pid=' in log and 'SYSRQ emergency sync done' in log
        check(ok and 'kguard: killed' in log and '[64] FAIL' not in log, f'smp{smp} release: user crash report + core file, oops archived, bugreport', log)
        clean(disk)
    if 'watchdog' in ONLY:
        disk = make_disk(f'wd{smp}', 'softlockup,hung')
        code, log = boot(f'wd{smp}', disk, 'stab.probe watchdog_thresh=3 hung_task_timeout_secs=5', smp)
        for l in stab_lines(log): print('   ', l)
        check(code == 33 and 'STAB DONE failures=0' in log and ('BUG: soft lockup - CPU#' in log or 'for the big kernel lock' in log)
              and 'INFO: task ' in log and 'blocked for more than 5 seconds' in log and 'Call trace' in log,
              f'smp{smp} watchdog: soft lockup and hung task reported and archived', log)
        clean(disk)
    if 'panic' in ONLY:
        for bus in ('ide', 'ahci', 'nvme'):
            disk = make_disk(f'pn{smp}{bus}', 'panic')
            code, log = boot(f'pn{smp}{bus}-1', disk, 'stab.probe', smp, bus)
            first_ok = code == 37 and 'STAB PANIC NOW' in log and '[64] CRASHLOG panic record written to disk' in log and 'Call trace' in log
            rec, why = crashlog_tools.record(disk)   # the host tool reads it too (a machine that no longer boots)
            first_ok = first_ok and bool(rec) and rec['pending'] and rec['kind'] == 'panic' and 'stab.probe: test panic' in rec['reason']
            set_mode(disk, 'check-panic')
            code2, log2 = boot(f'pn{smp}{bus}-2', disk, 'stab.probe', smp, bus)
            for l in stab_lines(log2): print('   ', l)
            second_ok = code2 == 33 and 'STAB PASS panic-archive' in log2 and 'the previous boot ended in a panic' in log2
            code3, log3 = boot(f'pn{smp}{bus}-3', disk, 'stab.probe', smp, bus)
            third_ok = code3 == 33 and 'the previous boot ended' not in log3
            check(first_ok and second_ok and third_ok, f'smp{smp} panic on {bus}: written at panic time, archived at the next boot, cleared',
                  log if not first_ok else log2 if not second_ok else log3)
            clean(disk)
        # its sectors may belong to another file now: never written. ext4 root: user space may rewrite /nexus/crash/pstore.bin
        # there (a FAT32 root without POSIX metadata keeps /nexus read-only for user space: EROFS)
        disk = make_disk(f'pc{smp}', 'pstore-changed', ext4=True)
        code, log = boot(f'pc{smp}', disk, 'stab.probe', smp, 'nvme')
        rec, why = crashlog_tools.record(disk)
        check(code == 37 and 'STAB PANIC NOW' in log and 'pstore.bin changed since boot' in log and 'panic record written' not in log
              and not (rec and rec.get('pending')), f'smp{smp} panic: a pstore.bin rewritten since boot is left alone', log)
        clean(disk)
    if 'ext4' in ONLY:
        disk = make_disk(f'e4{smp}', 'cycle', ext4=True)   # boot 1 panics, boot 2 checks (no host write to the ext4 volume)
        code, log = boot(f'e4{smp}-1', disk, 'stab.probe', smp, 'nvme')
        ok1 = code == 37 and '[64] CRASHLOG panic record written to disk' in log and '/var/log/nexus-crash' in log
        code, log2 = boot(f'e4{smp}-2', disk, 'stab.probe', smp, 'nvme')
        for l in stab_lines(log2): print('   ', l)
        check(ok1 and code == 33 and 'archive=/var/log/nexus-crash' in log2 and 'STAB PASS panic-archive' in log2 and 'STAB PASS user-segv' in log2,
              f'smp{smp} ext4 root: panic archived under /var/log/nexus-crash, user report there', log if not ok1 else log2)
        check(all(f'STAB PASS {m}' in log2 for m in ('crash-files', 'report-owner', 'report-name')) and '/var/log/nexus-crash was not root' in log2,
              f'smp{smp} ext4 root: the crash log is root\'s, a user report its user\'s, names stay one line', log2)
        check(all(f'STAB PASS {m}' in log2 for m in ('user-core', 'core-existing', 'core-symlink', 'core-foreign', 'core-sparse', 'core-limit')) and 'STAB DONE failures=0' in log2,
              f'smp{smp} ext4 root: core files are new files with holes, within RLIMIT_CORE', log2)
        clean(disk)
    if 'debug' in ONLY:
        image = OUT / 'nexus64-debug.img'
        if not image.exists():
            check(False, 'debug: out/nexus64-debug.img missing (python -I arch/x86_64/build.py build --debug)'); continue
        disk = make_disk(f'dbg{smp}', 'lockdep,slab,uaf,atomic,leak,user,oops')
        code, log = boot(f'dbg{smp}', disk, 'stab.probe', smp, image=image, timeout=600)
        for l in stab_lines(log): print('   ', l)
        expect = ['KDEBUG lockdep on', 'BUG: possible circular locking dependency', 'probe_lock_a', 'probe_lock_b',
                  'out-of-bounds write past the object (right redzone)', 'BUG: slab double free', 'BUG: slab use-after-free write',
                  'BUG: use-after-free write: freed page', 'BUG: sleeping function called with a spinlock held',
                  'KMEMLEAK unreferenced object', 'STAB PASS leak', 'STAB PASS user-core', 'STAB PASS oops', 'STAB DONE']
        missing = [e for e in expect if e not in log]
        check(code == 33 and not missing, f'smp{smp} debug kernel: every probe reported' + (f' (missing {missing})' if missing else ''), log)
        set_mode(disk, 'doublefree')
        code, log = boot(f'dbg{smp}-df', disk, 'stab.probe', smp, image=image)
        check(code == 37 and 'double free / use after free of page' in log and 'allocated at' in log and 'freed at' in log,
              f'smp{smp} debug kernel: page double free reported with both sites (panic)', log)
        clean(disk)

failed = [w for ok, w in results if not ok]
print(f'SUMMARY stab: {len(results) - len(failed)}/{len(results)} passed')
sys.exit(1 if failed else 0)
