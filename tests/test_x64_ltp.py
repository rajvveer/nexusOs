"""The Linux Test Project on NexusOS (kabi3, wave 3).

LTP (release tarball pinned in arch/x86_64/kabi3-lock.json) is configured for x86_64-linux-gnu and cross-built with zig
cc (tests/conformance/build_ltp.py: libltp + libs + every test of the chosen groups, stripped).
This script makes a FAT staging image (apps64.img grown) with /opt/ltp/{bin,runtest,groups}, /etc/passwd + /etc/group
(root, bin, daemon, nobody/nogroup as LTP expects) and the current /bin/kabi3, converts it to an ext4 root (POSIX
permissions, ownership, links: what LTP's fs and syscalls tests assume) and boots it with /nexus/test-kabi3 +
/nexus/kabi3-only=ltp: /bin/kabi3 (root, pid 1) runs every runtest line ("[64] LTP <group> <tag> PASS|FAIL|BROK|CONF|
WARN|TIMEOUT|NOTBUILT|SHELL"). Summary: per-group counts in WORKDIR/ltp-summary.txt.
Usage: python -I tests/test_x64_ltp.py WORKDIR [LTP_OUT_DIR] [--groups syscalls,mm,...] [--smp 2] [--accel whpx|tcg] [--size MB] [--minimal]
       [--monitor PORT] [--busybox PATH] [--libgcc PATH]
       (defaults under nexus_paths NEXUS_CONFORMANCE: ltp/, busybox/busybox, libgcc/libgcc_s.so.1)
"""
from pathlib import Path
import importlib.util
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests')); import nexus_paths  # noqa: E402
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
args = sys.argv[1:]
def option(name, default):
    if name in args: i = args.index(name); value = args[i + 1]; del args[i:i + 2]; return value
    return default
groups = option('--groups', 'syscalls,syscalls-ipc,mm,fs,fs_perms_simple,sched,pty').split(',')   # (LTP: ipc = syscalls-ipc; timer tests are in syscalls)
smp = int(option('--smp', '2')); accel = option('--accel', 'whpx'); size_mb = int(option('--size', '700'))
minimal = '--minimal' in args
if minimal: args.remove('--minimal')
monitor = option('--monitor', '')   # an HMP port (tests/conformance/sample.py)
busybox = Path(option('--busybox', str(nexus_paths.conformance() / 'busybox' / 'busybox')))   # Debian busybox-static (kabi3-lock.json): /bin/sh + applets
libgcc = Path(option('--libgcc', str(nexus_paths.conformance() / 'libgcc' / 'libgcc_s.so.1')))   # Debian libgcc-s1 (kabi3-lock.json): glibc's pthread_exit/pthread_cancel unwinder
WORK = Path(args[0]); LTP = Path(args[1]) if len(args) > 1 else nexus_paths.conformance() / 'ltp'; WORK.mkdir(parents=True, exist_ok=True)
def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m
fatput = module('fatput', ROOT / 'userland/fatput.py'); fat2ext4 = module('fat2ext4', ROOT / 'userland/fat2ext4.py')
fat = WORK / 'ltp-fat.img'; disk = WORK / 'ltp-ext4.img'
shutil.copyfile(OUT / 'apps64.img', fat)
subprocess.run([sys.executable, '-I', str(ROOT / 'storage.py'), str(size_mb), str(fat)], check=True, capture_output=True)
(WORK / 'marker').write_bytes(b'1'); (WORK / 'only').write_text('ltp'); (WORK / 'groups').write_text('\n'.join(groups) + '\n')
(WORK / 'passwd').write_text('root:x:0:0:root:/root:/bin/sh\ndaemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin\nbin:x:2:2:bin:/bin:/usr/sbin/nologin\n'
                             'nexus:x:1000:1000:nexus:/home/nexus:/bin/sh\nnobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n')
# LTP's kconfig checks (KCONFIG_PATH): what this kernel implements, in Linux's option names (not a real .config)
KCONFIG = '''CONFIG_64BIT=y
CONFIG_X86_64=y
CONFIG_SMP=y
CONFIG_MMU=y
CONFIG_MULTIUSER=y
CONFIG_PROC_FS=y
CONFIG_SYSFS=y
CONFIG_TMPFS=y
CONFIG_SHMEM=y
CONFIG_EXT4_FS=y
CONFIG_VFAT_FS=y
CONFIG_FUTEX=y
CONFIG_EPOLL=y
CONFIG_SIGNALFD=y
CONFIG_TIMERFD=y
CONFIG_EVENTFD=y
CONFIG_AIO=y
CONFIG_IO_URING=y
CONFIG_RSEQ=y
CONFIG_MEMBARRIER=y
CONFIG_ADVISE_SYSCALLS=y
CONFIG_FHANDLE=y
CONFIG_FILE_LOCKING=y
CONFIG_INOTIFY_USER=y
CONFIG_POSIX_MQUEUE=y
CONFIG_POSIX_TIMERS=y
CONFIG_HIGH_RES_TIMERS=y
CONFIG_SYSVIPC=y
CONFIG_KEYS=y
CONFIG_SECCOMP=y
CONFIG_SECCOMP_FILTER=y
CONFIG_SECURITY_LANDLOCK=y
CONFIG_CROSS_MEMORY_ATTACH=y
CONFIG_CHECKPOINT_RESTORE=y
CONFIG_NAMESPACES=y
CONFIG_UTS_NS=y
CONFIG_IPC_NS=y
CONFIG_USER_NS=y
CONFIG_PID_NS=y
CONFIG_NET_NS=y
CONFIG_SWAP=y
CONFIG_INET=y
CONFIG_IPV6=y
CONFIG_UNIX=y
CONFIG_PACKET=y
# CONFIG_BSD_PROCESS_ACCT is not set
# CONFIG_BPF_SYSCALL is not set
# CONFIG_FANOTIFY is not set
# CONFIG_USERFAULTFD is not set
# CONFIG_KEXEC is not set
# CONFIG_MODULES is not set
# CONFIG_HUGETLBFS is not set
# CONFIG_TRANSPARENT_HUGEPAGE is not set
# CONFIG_KSM is not set
# CONFIG_NUMA is not set
# CONFIG_QUOTA is not set
# CONFIG_IA32_EMULATION is not set
# CONFIG_X86_X32_ABI is not set
# CONFIG_KALLSYMS is not set
# CONFIG_UCLAMP_TASK is not set
# CONFIG_CACHESTAT_SYSCALL is not set
'''
(WORK / 'kconfig').write_text(KCONFIG)
(WORK / 'group').write_text('root:x:0:\ndaemon:x:1:\nbin:x:2:\nsys:x:3:\nadm:x:4:\nusers:x:100:\nnexus:x:1000:\nnogroup:x:65534:\n')
batch = ['fatput', str(fat), 'put', str(WORK / 'marker'), 'nexus/test-kabi3', 'put', str(WORK / 'only'), 'nexus/kabi3-only',
         'put', str(WORK / 'passwd'), 'etc/passwd', 'put', str(WORK / 'group'), 'etc/group',
         'mkdir', 'opt/ltp', 'mkdir', 'opt/ltp/bin', 'mkdir', 'opt/ltp/runtest', 'put', str(WORK / 'groups'), 'opt/ltp/groups', 'put', str(WORK / 'kconfig'), 'opt/ltp/kconfig']
if busybox.exists(): batch += ['put', str(busybox), 'bin/busybox']   # the runner links sh, cat, true... to it
if libgcc.exists(): batch += ['put', str(libgcc), 'lib/x86_64-linux-gnu/libgcc_s.so.1']   # else pthread_exit aborts ("libgcc_s.so.1 must be installed")
for f in sorted((LTP / 'runtest').iterdir()): batch += ['put', str(f), 'opt/ltp/runtest/' + f.name]
wanted = None
if minimal:   # only the programs the chosen runtest files start (quick experiments; helpers they exec are left out)
    wanted = set()
    for g in groups:
        for line in (LTP / 'runtest' / g).read_text(errors='replace').splitlines():
            words = line.split()
            if len(words) > 1 and not line.lstrip().startswith('#'): wanted.add(words[1])
for f in sorted((LTP / 'bin').iterdir()):
    helper = 'child' in f.name or 'helper' in f.name or f.name in ('execveat_errno', 'landlock_exec')   # (exec'd by tests)
    if wanted is None or f.name in wanted or helper: batch += ['put', str(f), 'opt/ltp/bin/' + f.name]
fatput.main(batch)
disk.unlink(missing_ok=True)
fat2ext4.convert(str(fat), str(disk), size_mib=size_mb + 400)   # room for the tests' files
fat.unlink(missing_ok=True)
serial = WORK / 'ltp.log'; serial.unlink(missing_ok=True)
command = [QEMU, '-m', '2048', '-smp', str(smp),
           '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-drive', f'file={disk},format=raw,if=ide',
           '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
           '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
if monitor: command += ['-monitor', f'tcp:127.0.0.1:{monitor},server,nowait']
command[1:1] = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap'] \
    if accel == 'whpx' else ['-cpu', 'max']
started = time.monotonic()
process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
try: process.communicate(timeout=6 * 3600)
except subprocess.TimeoutExpired: process.kill(); process.communicate(); print('FAIL: LTP run timed out')
disk.unlink(missing_ok=True)
log = serial.read_text(errors='replace')
lines = [l for l in log.splitlines() if l.startswith('[64] LTP')]
(WORK / 'ltp-summary.txt').write_text('\n'.join(lines) + '\n')
for l in lines:
    if l.startswith('[64] LTP GROUP') or l.startswith('[64] LTP DONE'): print(l)
for l in log.splitlines():
    if 'KERNEL_FAULT' in l or 'kguard' in l or 'uncontained' in l: print(' ', l)
print(f'({time.monotonic() - started:.0f} s) per-test results: {WORK / "ltp-summary.txt"}; done={"[64] LTP DONE" in log}')
