"""Linux ABI completeness campaign, wave 3 (kabi3): io_uring, rseq, POSIX message queues, openat2, splice/tee/vmsplice,
statmount/listmount, exec of a multithreaded process.

Boots the native x86-64 kernel with /nexus/test-kabi3 on a private copy of apps64.img (FAT root) or apps64-ext4.img
(ext4 root). The kernel runs /bin/kabi3 (arch/x86_64/kabi3_user.c) as the user and as root: io_uring setup/mmap/probe,
files (read/write/readv/writev/fsync, RW_CUR_POS, IOSQE_ASYNC on an io-wq worker, fixed buffers, registered + direct
files, path operations, statx, fallocate, ftruncate, fadvise/madvise, openat2, close), polls (FAST_POLL, multishot,
POLL_REMOVE, ASYNC_CANCEL of pending and running requests), timeouts (relative, count, remove, multishot), links,
hardlinks, CQE_SKIP_SUCCESS, LINK_TIMEOUT, DRAIN, splice/tee, EPOLL_CTL, epoll on the ring, registered eventfd,
sockets (multishot ACCEPT, CONNECT, SEND/RECV, MSG_WAITALL, SENDMSG/RECVMSG, SEND_ZC, provided buffers, ring-mapped
buffers + multishot RECV, SHUTDOWN, SOCKET/BIND/LISTEN), CQ overflow (NODROP), SQPOLL, MSG_RING, registered ring fds,
personalities, restrictions, hostile SQEs and arguments, exit with requests in flight; exec from a multithreaded
process with io_uring workers; rseq (glibc registration, cpu_id, abort on signal and on preemption, raw
registration with glibc's rseq off, bad signature SIGSEGV); POSIX message queues (limits, priorities, timeouts,
notification by signal and by thread, /dev/mqueue, fs.mqueue sysctls); openat2 RESOLVE_*; splice/tee/vmsplice;
statmount/listmount; kernel.io_uring_disabled. Then every ring, queue and page must be reclaimed.
Runs on 1, 2 and 4 CPUs (FAT root) and on 2 CPUs with the ext4 root.
Usage: python -I tests/test_x64_kabi3.py [WORKDIR] [--only smp1,smp2,smp4,ext4] [--accel tcg|whpx] [--cmdline TEXT] [--image FILE]
  --cmdline TEXT   kernel boot options (fw_cfg), for example test.sleep-delay=2000: every sleep inside a system call takes
                   up to 2 ms longer (blockio.c), which shows state used across a sleep
  --image FILE     boot this kernel instead of out/nexus64.img: out/nexus64-debug.img after `build.py build --debug`
  --area NAME      only one part of /bin/kabi3, for example net, poll, exec, audit, round2, lifetimes or own; "init 300" goes 300 times
                   through the protection of init and pid namespaces, with pauses from 100 ms to none between the steps
"""
from pathlib import Path
import importlib.util
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
args = sys.argv[1:]
only = None
accel = 'tcg'
if '--only' in args: i = args.index('--only'); only = set(args[i + 1].split(',')); del args[i:i + 2]
if '--accel' in args: i = args.index('--accel'); accel = args[i + 1]; del args[i:i + 2]
area = None   # debugging: --area NAME runs one part of /bin/kabi3 (/nexus/kabi3-only)
if '--area' in args: i = args.index('--area'); area = args[i + 1]; del args[i:i + 2]
cmdline = None
if '--cmdline' in args: i = args.index('--cmdline'); cmdline = args[i + 1]; del args[i:i + 2]
image = OUT / 'nexus64.img'
if '--image' in args: i = args.index('--image'); image = Path(args[i + 1]).resolve(); del args[i:i + 2]
WORK = Path(args[0]) if args else Path(r'C:\nexustest\native64-kabi3')
WORK.mkdir(parents=True, exist_ok=True)


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


fatput = module('fatput', ROOT / 'userland/fatput.py')
ext4lib = module('ext4lib', ROOT / 'userland/ext4lib.py')
EXPECT = [
    '[64] KABI3 PASS: io_uring setup', '[64] KABI3 PASS: io_uring files', '[64] KABI3 PASS: io_uring poll',
    '[64] KABI3 PASS: io_uring net', '[64] KABI3 PASS: io_uring misc', '[64] KABI3 PASS: io_uring in a Landlock sandbox',
    '[64] KABI3 PASS: async lifetimes: select', '[64] KABI3 PASS: async lifetimes: a watched', '[64] KABI3 PASS: async lifetimes: io_destroy', '[64] KABI3 PASS: async lifetimes: io_uring',
    '[64] KABI3 PASS: exec from a multithreaded process', '[64] KABI3 PASS: signals sent during exec',
    '[64] KABI3 PASS: rseq: glibc registration', '[64] KABI3 PASS: rseq: preemption', '[64] KABI3 PASS: rseq raw',
    '[64] KABI3 PASS: POSIX message queues', '[64] KABI3 PASS: openat2', '[64] KABI3 PASS: splice',
    '[64] KABI3 PASS: own state',
    '[64] KABI3 PASS: statmount/listmount', '[64] KABI3 PASS: kernel.io_uring_disabled',
    '[64] KABI3 PASS: ENOSYS audit calls', '[64] KABI3 PASS: init protection', '[64] KABI3 PASS: ext4 quarantine', '[64] KABI3 PASS: O_ASYNC', '[64] KABI3 PASS: zombie', '[64] KABI3 PASS: exit releases files', '[64] KABI3 PASS: pthread_exit', '[64] KABI3 PASS: unlinked FIFO', '[64] KABI3 PASS: abi3b PATH_MAX', '[64] KABI3 PASS: abi3b bpf', '[64] KABI3 PASS: abi3b mounts', '[64] KABI3 PASS: abi3b memory', '[64] KABI3 PASS: abi3b io', '[64] KABI3 PASS: abi3b uring', '[64] KABI3 PASS: abi3b sched', '[64] KABI3 PASS: abi3b fs', '[64] KABI3 ALL PASSED (user)', '[64] KABI3 ALL PASSED (root)',
    '[64] PASS kabi3: io_uring, rseq, POSIX mqueue', '[64] PASS kabi3 as root',
    '[64] PASS kabi3 campaign rings and message queues released', '[64] PASS kabi3 campaign pages reclaimed',
    '[64] KABI3 CAMPAIGN PASSED',
]
FORBIDDEN = ('[64] FAIL', 'KERNEL_FAULT', 'KABI3 FAIL', 'uncontained kernel exception', 'ENOSYS syscall=', 'Unsupported clone flags', 'kguard')
CASES = [('smp1', 1, 'fat'), ('smp2', 2, 'fat'), ('smp4', 4, 'fat'), ('ext4', 2, 'ext4')]
failed = []
for tag, smp, root in CASES:
    if only and tag not in only: continue
    disk = WORK / (tag + '-disk.img')
    if root == 'fat':
        shutil.copyfile(OUT / 'apps64.img', disk)
        marker = WORK / 'marker'; marker.write_bytes(b'1')
        fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-kabi3'])
        if area: only_file = WORK / 'only'; only_file.write_text(area); fatput.main(['fatput', str(disk), 'put', str(only_file), 'nexus/kabi3-only'])
    else:
        shutil.copyfile(OUT / 'apps64-ext4.img', disk)
        fs = ext4lib.Writer(str(disk)); fs.ensure_dir(['nexus'], 0o755, 0, 0); fs.put_bytes(b'1', 'nexus/test-kabi3', 0o644, 0, 0); fs.close()
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [QEMU, '-cpu', 'max', '-m', '1024', '-smp', str(smp),
               '-drive', f'file={image},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide',
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    if accel == 'whpx':   # WHPX rejects -cpu max; RDRAND is needed (dynamic ELFs ask for secure entropy)
        command[1:3] = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap']
    if cmdline: command += ['-fw_cfg', 'name=opt/nexus/cmdline,string=' + cmdline.replace(',', ',,')]
    started = time.monotonic()
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        output = process.communicate(timeout=3000 if cmdline else 900)[0]
    except subprocess.TimeoutExpired:
        process.kill(); output = process.communicate()[0]
        print(f'FAIL {tag}: timed out'); print(serial.read_text(errors='replace')[-4000:]); failed.append(tag); disk.unlink(missing_ok=True); continue
    log = serial.read_text(errors='replace')
    disk.unlink(missing_ok=True)
    for line in log.splitlines():
        if 'KABI3' in line or 'FAIL' in line or 'FAULT' in line or 'ENOSYS' in line or 'kguard' in line:
            print(' ', line[:300])
    problems = []
    if process.returncode != 33: problems.append(f'exit code {process.returncode}')
    problems += [f'forbidden: {bad}' for bad in FORBIDDEN if bad in log]
    wanted = [f'[64] KABI3 ALL PASSED ({who})' for who in ('user', 'root')] + ['[64] KABI3 CAMPAIGN PASSED'] if area else EXPECT
    problems += [f'missing: {text}' for text in wanted if text not in log]
    if root == 'ext4' and '[64] PASS native ATA/ext4 root mount' not in log: problems.append('no ext4 root')
    if cmdline and 'test.sleep-delay' in cmdline and '[64] TEST sleep-delay active' not in log: problems.append('the delay never ran')
    if problems:
        print(f'FAIL {tag}: ' + '; '.join(problems)); print(log[-3000:]); failed.append(tag); continue
    print(f'PASS {tag} (smp={smp}, {root} root) in {time.monotonic() - started:.1f} s', flush=True)
if failed:
    print('FAIL kabi3 campaign: ' + ', '.join(failed)); sys.exit(1)
print('PASS kabi3 campaign: io_uring, rseq, POSIX message queues, openat2, splice, statmount/listmount')
