"""Files served by a FUSE daemon that is slow, wrong, dead or silent (arch/x86_64/fuse.c, shmem.c, kernel.c, mount.c).

Boots the native x86-64 kernel with /nexus/test-fuse on a private copy of apps64.img (FAT root). The kernel runs /bin/fuse64
(arch/x86_64/fuse_user.c), daemon and user in one, as root. Cases, each in a process of its own with its own time limit:
files (read, write, mmap, msync, fsync, truncate, names; the same contents after a new mount), background (stores into a
mapping reach the daemon without msync), signals (a handled one waits for the answer, a fatal one ends the process at once),
errors (EIO/ENOSPC from the daemon: read, SIGBUS, write, fsync, close once, exec), cut (close, truncate and munmap by another
thread while the daemon is asked), buffers (a system call's own buffers lie in a mapped file of the daemon: read, write,
readv, recvmsg with descriptors, epoll_wait, pipe, futex, nanosleep, stat), detach (umount -l under waiting calls, and with
dirty data and a silent daemon), dead (the daemon is killed), hanging (every kind of waiting call can be killed; another
mount, its write-back and sync(2) go on; umount can be killed, umount -f works), small (many files, four processes), changes
(names, types and inode numbers change behind the kernel's back; renames), unlinked (nobody waits for RELEASE), namespace
(EPERM in a user namespace; a user's mount in a private mount namespace), exec (a program from the daemon), limits (how long
sync(2), syncfs(2), umount -l and root at a user's mount wait for a daemon that is slow, silent or not theirs).
Then every mount, process and page must be gone. Runs on 2 and 4 CPUs.
Usage: python -I tests/test_x64_fuse.py [WORKDIR] [--only smp2,smp4] [--accel tcg|whpx] [--case NAME]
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
case = None   # debugging: --case NAME runs one of them (/nexus/fuse-only)
if '--case' in args: i = args.index('--case'); case = args[i + 1]; del args[i:i + 2]
WORK = Path(args[0]) if args else Path(r'C:\nexustest\native64-fuse')
WORK.mkdir(parents=True, exist_ok=True)
spec = importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py')
fatput = importlib.util.module_from_spec(spec); spec.loader.exec_module(fatput)
NAMES = ['files', 'background', 'signals', 'errors', 'cut', 'buffers', 'detach', 'dead', 'hanging', 'small', 'changes', 'unlinked', 'namespace', 'exec', 'limits']
EXPECT = [f'[64] FUSE PASS: {name}' for name in ([case] if case else NAMES)] + [
    '[64] FUSE ALL PASSED', '[64] PASS FUSE: files, write-back', '[64] PASS FUSE campaign mounts released',
    '[64] PASS FUSE campaign pages reclaimed', '[64] FUSE CAMPAIGN PASSED']
FORBIDDEN = ('[64] FAIL', 'KERNEL_FAULT', 'FUSE FAIL', 'uncontained kernel exception', 'ENOSYS syscall=', 'Unsupported clone flags', 'kguard')
failed = []
for tag, smp in (('smp2', 2), ('smp4', 4)):
    if only and tag not in only: continue
    disk, serial = WORK / (tag + '-disk.img'), WORK / (tag + '.log')
    shutil.copyfile(OUT / 'apps64.img', disk); serial.unlink(missing_ok=True)
    for name, text in [('test-fuse', '1')] + ([('fuse-only', case)] if case else []):
        marker = WORK / name; marker.write_text(text); fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/' + name]); marker.unlink()
    command = [QEMU, '-cpu', 'max', '-m', '1024', '-smp', str(smp),
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide',
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    if accel == 'whpx':   # WHPX rejects -cpu max; RDRAND is needed (dynamic ELFs ask for secure entropy)
        command[1:3] = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap']
    started = time.monotonic()
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT); hung = False
    try: output = process.communicate(timeout=600)[0]
    except subprocess.TimeoutExpired: process.kill(); output = process.communicate()[0]; hung = True
    log = serial.read_text(errors='replace') if serial.exists() else ''; disk.unlink(missing_ok=True)
    for line in log.splitlines():
        if any(word in line for word in ('FUSE PASS', 'FUSE FAIL', 'FUSE NOTE', 'FAIL', 'FAULT', 'LEAK', 'OWNERSHIP', 'ENOSYS', 'kguard')): print(' ', line[:300])
    problems = ['no end after 600 s'] if hung else [f'exit code {process.returncode}'] if process.returncode != 33 else []
    problems += [f'forbidden: {bad}' for bad in FORBIDDEN if bad in log] + [f'missing: {text}' for text in EXPECT if text not in log]
    if problems:
        print(f'FAIL {tag}: ' + '; '.join(problems)); print(output.decode('utf-8', 'replace')[-500:]); print(log[-3000:]); failed.append(tag); continue
    print(f'PASS {tag} (smp={smp}) in {time.monotonic() - started:.1f} s', flush=True)
if failed: print('FAIL FUSE campaign: ' + ', '.join(failed)); sys.exit(1)
print('PASS FUSE campaign: files of a daemon that is slow, wrong, dead or silent')
