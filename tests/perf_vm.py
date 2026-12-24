"""Performance VM harness (perf3, wave 3): the desktop launcher's real machine, driven headlessly.

PerfVm boots out/nexus64.img with a desktop disk the way `build.py desktop` does (q35, NVMe root, e1000e, xHCI keyboard +
tablet, virtio-vga, AC'97, -smp desktop_cpu_count(), 2 GiB, WHPX with the launcher's CPU model when available) except:
the root disk is a throw-away qcow2 overlay (tests/overlay_stage.py stages this tree's Aurora and launch files into it,
the base image is only read), the display is `none` (QMP screendump reads the same scanout), audio goes to QEMU's `none`
(or `wav`) backend instead of DirectSound, and QMP/serial are files/ports in WORK.

Measurement helpers:
- Serial: incremental reader, host monotonic arrival time of every marker line (`mark(pattern)`).
- Screen: QMP screendump to WORK/frame.ppm; rows are read straight from the PPM (no full decode) for cursor probes.
- Kernel counters without guest activity: QMP `xp` of the kernel's tick_cpus[] (tick.c) at its physical address
  (symbol from out/kernel.elf minus KERNEL_VMA; the BIOS boot loads the kernel at its link address), checked for
  plausibility. Gives per-CPU idle entries (wake-ups), interrupts, timer events.
- Host: the QEMU process's CPU time (GetProcessTimes) and working set.
"""
from pathlib import Path
import ctypes
import importlib.util
import json
import os
import re
import socket
import struct
import subprocess
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
KERNEL_VMA = 0xFFFFFFFF80000000


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec); spec.loader.exec_module(value); return value


build = module('perf_build', ROOT / 'arch/x86_64/build.py')
overlay_stage = module('perf_overlay_stage', ROOT / 'tests/overlay_stage.py')


def elf_symbols(path):
    """{name: (address, size)} of the OBJECT and FUNC symbols of an ELF64 file."""
    elf = Path(path).read_bytes()
    h = struct.unpack_from('<16sHHIQQQIHHHHHH', elf); shoff, shent, shnum = h[6], h[11], h[12]
    secs = [struct.unpack_from('<IIQQQQIIQQ', elf, shoff + i * shent) for i in range(shnum)]
    out = {}
    for s in secs:
        if s[1] != 2: continue
        off, size, link, ent = s[4], s[5], s[6], s[9]; stroff = secs[link][4]
        for j in range(size // ent):
            name, info, other, shndx, value, sz = struct.unpack_from('<IBBHQQ', elf, off + j * ent)
            if (info & 0xF) in (1, 2) and value:
                end = elf.index(b'\0', stroff + name); out[elf[stroff + name:end].decode()] = (value, sz)
    return out


SYSCALLS = dict(enumerate('read write open close stat fstat lstat poll lseek mmap mprotect munmap brk rt_sigaction rt_sigprocmask '
    'rt_sigreturn ioctl pread64 pwrite64 readv writev access pipe select sched_yield mremap msync mincore madvise shmget shmat shmctl '
    'dup dup2 pause nanosleep getitimer alarm setitimer getpid sendfile socket connect accept sendto recvfrom sendmsg recvmsg shutdown '
    'bind listen getsockname getpeername socketpair setsockopt getsockopt clone fork vfork execve exit wait4 kill uname semget semop '
    'semctl shmdt msgget msgsnd msgrcv msgctl fcntl flock fsync fdatasync truncate ftruncate getdents getcwd chdir fchdir rename mkdir '
    'rmdir creat link unlink symlink readlink chmod fchmod chown fchown lchown umask gettimeofday getrlimit getrusage sysinfo times '
    'ptrace getuid syslog getgid setuid setgid geteuid getegid setpgid getppid getpgrp setsid'.split()))
SYSCALLS.update({137: 'statfs', 138: 'fstatfs', 157: 'prctl', 158: 'arch_prctl', 186: 'gettid', 202: 'futex', 217: 'getdents64',
                 218: 'set_tid_address', 228: 'clock_gettime', 230: 'clock_nanosleep', 231: 'exit_group', 232: 'epoll_wait',
                 233: 'epoll_ctl', 257: 'openat', 262: 'newfstatat', 270: 'pselect6', 271: 'ppoll', 273: 'set_robust_list',
                 281: 'epoll_pwait', 284: 'eventfd', 285: 'fallocate', 290: 'eventfd2', 291: 'epoll_create1', 292: 'dup3',
                 293: 'pipe2', 302: 'prlimit64', 318: 'getrandom', 319: 'memfd_create', 332: 'statx', 334: 'rseq', 435: 'clone3',
                 439: 'faccessat2', 160: 'setrlimit', 165: 'mount', 200: 'tkill', 234: 'tgkill', 247: 'waitid', 254: 'inotify_add_watch',
                 253: 'inotify_init', 294: 'inotify_init1', 288: 'accept4', 299: 'recvmmsg', 307: 'sendmmsg', 309: 'getcpu',
                 324: 'membarrier', 266: 'symlinkat', 267: 'readlinkat', 268: 'fchmodat', 269: 'faccessat', 263: 'unlinkat',
                 264: 'renameat', 316: 'renameat2', 258: 'mkdirat', 280: 'utimensat', 191: 'getxattr', 192: 'lgetxattr', 193: 'fgetxattr',
                 204: 'sched_getaffinity', 203: 'sched_setaffinity', 142: 'sched_setparam', 144: 'sched_setscheduler', 141: 'setpriority',
                 140: 'getpriority', 161: 'chroot', 272: 'unshare', 308: 'setns', 317: 'seccomp', 283: 'timerfd_create',
                 286: 'timerfd_settime', 289: 'signalfd4', 425: 'io_uring_setup', 448: 'process_mrelease', 56: 'clone'})


class FILETIME(ctypes.Structure):
    _fields_ = [('low', ctypes.c_uint32), ('high', ctypes.c_uint32)]


def host_usage(handle):
    c, e, k, u = FILETIME(), FILETIME(), FILETIME(), FILETIME()
    if not ctypes.windll.kernel32.GetProcessTimes(ctypes.c_void_p(int(handle)), ctypes.byref(c), ctypes.byref(e), ctypes.byref(k), ctypes.byref(u)):
        return 0.0
    return ((k.high << 32 | k.low) + (u.high << 32 | u.low)) / 1e7


class Qmp:
    def __init__(self, port, timeout=60):
        deadline = time.time() + timeout
        while True:
            try: self.s = socket.create_connection(('127.0.0.1', port), timeout=60); break
            except OSError:
                if time.time() > deadline: raise
                time.sleep(.2)
        self.f = self.s.makefile('rwb'); self.read(); self.cmd('qmp_capabilities')

    def read(self):
        while True:
            line = self.f.readline()
            if not line: raise EOFError('QMP closed')
            message = json.loads(line)
            if 'event' not in message: return message

    def cmd(self, name, arguments=None):
        request = {'execute': name}
        if arguments is not None: request['arguments'] = arguments
        self.f.write(json.dumps(request).encode() + b'\n'); self.f.flush()
        reply = self.read()
        if 'error' in reply: raise RuntimeError(reply['error'])
        return reply.get('return')

    def hmp(self, line): return self.cmd('human-monitor-command', {'command-line': line})

    def close(self):
        try: self.s.close()
        except OSError: pass


# tick.c struct tick_cpu (the kernel's bool is 4 bytes): bool busy, stopped, parked (16 bytes with padding); u64 idle_calls,
# idle_sleeps, idle_entry, idle_exit, sleep_ns, expires, last_stop, local, resched, tlb, spurious, pit, irqs, events,
# mark_irqs, mark_events, early, target, spun; bool precise -> 176 bytes (the stride is taken from the symbol size / MAX_CPUS).
TICK_FIELDS = ['idle_calls', 'idle_sleeps', 'idle_entry', 'idle_exit', 'sleep_ns', 'expires', 'last_stop', 'local', 'resched', 'tlb',
               'spurious', 'pit', 'irqs', 'events', 'mark_irqs', 'mark_events', 'early', 'target', 'spun']
TICK_FIRST_WORD = 2
MAX_CPUS = 32


class PerfVm:
    def __init__(self, work, disk, files=None, smp=None, accel='auto', memory='2048', qmp_port=4850, cmdline='', audio_wav=None,
                 tree=ROOT, extra=(), irqchip=None, cpu_extra='', reuse_overlay=False):
        """reuse_overlay: boot the overlay a previous PerfVm left in WORK (close(keep_overlay=True)) - a reboot."""
        self.work = Path(work); self.work.mkdir(parents=True, exist_ok=True)
        for old in self.work.iterdir():
            if old.is_file() and old.suffix in ('.log', '.ppm', '.qcow2', '.png') and not (reuse_overlay and old.suffix == '.qcow2'): old.unlink()
        self.tree = Path(tree); out = self.tree / 'arch/x86_64/out'
        self.serial = self.work / 'serial.log'; self.overlay = self.work / 'overlay.qcow2'
        staged = {'sbin/init': out / 'desktop.elf', 'bin/aurora-app': out / 'aurora_app.elf', 'nexus/desktop.args': b'--aurora\n'}
        staged.update(files or {})
        self.staged_bytes = 0 if reuse_overlay and self.overlay.exists() else overlay_stage.stage(Path(disk), self.overlay, staged)
        if accel == 'auto': accel = 'whpx' if build.whpx_available() else 'tcg'
        self.accel = accel
        self.smp = smp or build.desktop_cpu_count()
        cpu = build.desktop_cpu_options(force_tcg=accel != 'whpx', launcher=True)   # as the launcher (this VM is unthrottled too)
        if irqchip: cpu = [re.sub(r'kernel-irqchip=\w+', 'kernel-irqchip=' + irqchip, a) for a in cpu]   # experiment: WHPX in-kernel APIC
        if cpu_extra: cpu[cpu.index('-cpu') + 1] += cpu_extra
        machine = build.desktop_machine_options(self.overlay)
        machine = [a.replace(f'file={self.overlay},format=raw', f'file={self.overlay},format=qcow2') if isinstance(a, str) else a for a in machine]
        machine = [str(a) for a in machine]
        boot = out / 'nexus64.img'
        machine = [a.replace(str(OUT / 'nexus64.img'), str(boot)) for a in machine]
        i = machine.index('-display'); machine[i + 1] = 'none'
        audio = ['-audiodev', f'wav,id=snd0,path={audio_wav},out.frequency=48000' if audio_wav else 'none,id=snd0', '-device', 'AC97,audiodev=snd0']
        self.qmp_port = qmp_port
        command = [QEMU, *cpu, '-smp', str(self.smp), '-m', memory, *machine, '-name', 'NexusOS perf',
                   '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', *audio,
                   '-serial', f'file:{self.serial}', '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
                   '-qmp', f'tcp:127.0.0.1:{qmp_port + 1},server=on,wait=off', '-no-reboot', *extra]   # +1: the sampler's monitor
        if cmdline: command += ['-fw_cfg', f'name=opt/nexus/cmdline,string={cmdline}']
        (self.work / 'cmd.json').write_text(json.dumps(command, indent=1))
        syms = elf_symbols(out / 'kernel.elf')
        self.tick_cpus = syms.get('tick_cpus')
        self.width, self.height = 1920, 1080
        self.frame = self.work / 'frame.ppm'
        self._text = ''; self._offset = 0; self.marks = []   # (host seconds since start, line)
        self._lock = threading.Lock(); self._stop = False
        self.t0 = time.perf_counter()
        self.proc = subprocess.Popen(command, stdout=(self.work / 'qemu.log').open('wb'), stderr=subprocess.STDOUT)
        self.unthrottled = build.unthrottle(self.proc.pid)
        self._reader = threading.Thread(target=self._read_serial, daemon=True); self._reader.start()
        self.q = Qmp(qmp_port)

    # ---- serial: a reader thread timestamps every line as it arrives (5 ms polling) ----
    def _read_serial(self):
        pending = b''
        while not self._stop:
            data = b''
            if self.serial.exists():
                with self.serial.open('rb') as f:
                    f.seek(self._offset); data = f.read()
            if data:
                now = time.perf_counter() - self.t0
                self._offset += len(data); pending += data
                cut = pending.rfind(b'\n') + 1
                if cut:
                    chunk = pending[:cut].decode('latin1'); pending = pending[cut:]
                    with self._lock:
                        for line in chunk.splitlines(): self.marks.append((now, line))
                        self._text += chunk
            elif self.proc.poll() is not None:
                break
            time.sleep(.005)

    def text(self):
        with self._lock: return self._text

    def check(self):
        t = self.text()
        bad = re.search(r'KERNEL_FAULT|USER_FAULT[^\n]*|\[64\] FAIL[^\n]*|DESKTOP RESOURCE LEAK', t)
        if bad: raise AssertionError('guest fault: ' + bad.group(0) + '\n' + t[-3000:])
        if self.proc.poll() is not None: raise AssertionError('VM exited\n' + t[-3000:])
        return t

    def wait(self, pattern, after=0, seconds=300, poll=.01):
        end = time.perf_counter() + seconds
        while time.perf_counter() < end:
            t = self.check(); m = re.search(pattern, t[after:])
            if m: return m
            time.sleep(poll)
        raise TimeoutError(pattern)

    def mark_time(self, pattern, after_time=0.0):
        """Host time (seconds since QEMU start) at which the first serial line matching pattern arrived."""
        with self._lock: marks = list(self.marks)
        for t, line in marks:
            if t >= after_time and re.search(pattern, line): return t
        return None

    def now(self): return time.perf_counter() - self.t0

    # ---- input (USB tablet: absolute; keyboard) ----
    def abs_move(self, x, y):
        # Aurora maps v -> v * (w - 1) / 32767 rounded down: the ceiling makes that land exactly on x
        ax, ay = -(-x * 32767 // (self.width - 1)), -(-y * 32767 // (self.height - 1))
        self.q.cmd('input-send-event', {'device': 'video0', 'head': 0, 'events': [{'type': 'abs', 'data': {'axis': 'x', 'value': ax}},
                                                                                  {'type': 'abs', 'data': {'axis': 'y', 'value': ay}}]})

    def home(self, x, y):
        self.abs_move(x + 37, y + 23); time.sleep(.08); self.abs_move(x, y); time.sleep(.15)

    def button(self, name, down):
        self.q.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': name, 'down': down}}]})

    def click(self, name='left'):
        self.button(name, True); time.sleep(.08); self.button(name, False); time.sleep(.08)

    def key(self, name, down):
        self.q.cmd('input-send-event', {'events': [{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': name}}}]})

    def tap(self, *names, hold=.04):
        for n in names: self.key(n, True); time.sleep(hold)
        for n in reversed(names): self.key(n, False); time.sleep(hold)

    def type(self, text):
        plain = {' ': 'spc', '-': 'minus', '.': 'dot', '/': 'slash', '=': 'equal'}
        for ch in text:
            self.tap(plain.get(ch, ch)); time.sleep(.03)

    # ---- screen ----
    def screendump(self):
        self.q.cmd('screendump', {'filename': str(self.frame)})

    def rows(self, y0, y1):
        """RGB bytes of rows y0..y1-1 of the last screendump (stride = 3 * width)."""
        with self.frame.open('rb') as f:
            head = f.read(64)
            m = re.match(rb'P6\s+(\d+)\s+(\d+)\s+(\d+)\s', head)
            w, h = int(m.group(1)), int(m.group(2)); base = m.end()
            self.width, self.height = w, h
            y0 = max(0, y0); y1 = min(h, y1)
            f.seek(base + y0 * w * 3); return f.read((y1 - y0) * w * 3), y0, w

    def image(self):
        from PIL import Image
        with Image.open(self.frame) as im: return im.convert('RGB')

    def shot(self, label):
        self.screendump(); self.image().save(self.work / f'{label}.png')

    # ---- kernel counters (QMP xp, no guest activity) ----
    def physical_words(self, address, count):
        text = self.q.hmp(f'xp /{count}gx {address:#x}')
        words = [int(v, 16) for v in re.findall(r'0x[0-9a-fA-F]{16}', text)]
        if len(words) != count: raise ValueError('xp read failed: ' + text[:200])
        return words

    def tick_counters(self):
        """Per-CPU tick.c counters: {cpu: {field: value}} (None if the symbol is unknown)."""
        if not self.tick_cpus: return None
        address, size = self.tick_cpus[0] - KERNEL_VMA, self.tick_cpus[1]
        stride = size // MAX_CPUS
        if stride * MAX_CPUS != size or stride < 8 * (TICK_FIRST_WORD + len(TICK_FIELDS)): raise ValueError('unexpected tick_cpus layout')
        out = {}
        for cpu in range(self.smp):
            words = self.physical_words(address + cpu * stride, stride // 8)
            out[cpu] = dict(zip(TICK_FIELDS, words[TICK_FIRST_WORD:TICK_FIRST_WORD + len(TICK_FIELDS)]))
            if out[cpu]['idle_sleeps'] > out[cpu]['idle_calls']: raise ValueError('implausible tick counters (layout changed?)')
        return out

    WAKE_NAMES = ['task_timer', 'work_pending', 'network', 'sound', 'usb', 'writeback/journal/gc', 'adjtime', 'power', 'gpu', 'cap']

    def wake_sources(self):
        """tick.c tick_wake_sources (why the boot CPU armed each idle event) and the last task-timer owners."""
        syms = getattr(self, '_syms', None) or elf_symbols(self.tree / 'arch/x86_64/out/kernel.elf'); self._syms = syms
        if 'tick_wake_sources' not in syms: return None
        a, size = syms['tick_wake_sources']
        words = self.physical_words(a - KERNEL_VMA, size // 8)
        names = self.WAKE_NAMES + [f'poller{i}' for i in range(len(words) - len(self.WAKE_NAMES))]
        comms = []
        if 'tick_wake_comm' in syms:
            c, csize = syms['tick_wake_comm']
            raw = b''.join(struct.pack('<Q', w) for w in self.physical_words(c - KERNEL_VMA, csize // 8))
            comms = [raw[i:i + 16].split(b'\0')[0].decode('latin1') for i in range(0, len(raw), 16)]
        return {'counts': dict(zip(names, words)), 'task_comms': comms}

    def host_cpu(self): return host_usage(self.proc._handle)

    # ---- RIP sampling of every vCPU (HMP `info registers -a`, no pause) ----
    def start_sampler(self, interval=.02):
        self.samples = []; self._sampling = True
        port = self.qmp_port + 1
        def run():
            q = Qmp(port)   # a second QMP connection: the main one stays free for input and screendumps
            try:
                while self._sampling and self.proc.poll() is None:
                    t = time.perf_counter() - self.t0
                    try: text = q.hmp('info registers -a')
                    except Exception: break
                    for block in re.split(r'\n(?=CPU#\d+)', text):
                        m = re.match(r'CPU#(\d+)', block.strip())
                        rip = re.search(r'RIP=([0-9a-fA-F]+)', block); cpl = re.search(r'CPL=(\d)', block); hlt = re.search(r'HLT=(\d)', block)
                        if m and rip and cpl: self.samples.append((t, int(m.group(1)), int(rip.group(1), 16), int(cpl.group(1)), bool(hlt and hlt.group(1) == '1')))
                    time.sleep(interval)
            finally: q.close()
        self._sampler = threading.Thread(target=run, daemon=True); self._sampler.start()

    def stop_sampler(self):
        self._sampling = False
        if getattr(self, '_sampler', None): self._sampler.join(10)
        return self.samples

    def profile(self, samples, t0=0.0, t1=1e18):
        """Idle/kernel/user shares and the top kernel functions of the samples between t0 and t1."""
        if not hasattr(self, '_funcs'):
            syms = elf_symbols(self.tree / 'arch/x86_64/out/kernel.elf')
            out = self.tree / 'arch/x86_64/out'   # kernel.bin is compressed since boot3's M1: the flat image is kernel-flat.bin
            self._kbin = ((out / 'kernel-flat.bin') if (out / 'kernel-flat.bin').exists() else (out / 'kernel.bin')).read_bytes()
            self._funcs = sorted((a, s, n) for n, (a, s) in syms.items() if a >= KERNEL_VMA)
            self._addrs = [f[0] for f in self._funcs]
        kbin = self._kbin
        def halted(s):   # HLT=1, or (WHPX) a kernel RIP right after a `hlt` instruction
            if s[4]: return True
            off = s[2] - KERNEL_VMA - 0x100000 - 1
            return s[3] == 0 and 0 <= off < len(kbin) and kbin[off] == 0xF4
        samples = [(t, c, rip, cpl, halted((t, c, rip, cpl, h))) for t, c, rip, cpl, h in samples]
        import bisect
        from collections import Counter
        def sym(rip):
            i = bisect.bisect_right(self._addrs, rip) - 1
            if i < 0: return '?'
            a, s, n = self._funcs[i]
            return n if not s or rip < a + s else n + '+?'
        rows = [s for s in samples if t0 <= s[0] < t1]
        if not rows: return None
        idle = [s for s in rows if s[4]]; kern = [s for s in rows if not s[4] and s[3] == 0]; user = [s for s in rows if s[3] == 3]
        n = len(rows)
        return {'samples': n, 'idle_pct': round(100 * len(idle) / n, 1), 'kernel_pct': round(100 * len(kern) / n, 1), 'user_pct': round(100 * len(user) / n, 1),
                'top_kernel': Counter(sym(s[2]) for s in kern).most_common(25)}

    # ---- in-kernel profiler (perfprof.c, boot option perf.prof): read with QMP pmemsave, no guest activity ----
    def perfprof(self):
        syms = getattr(self, '_syms', None) or elf_symbols(self.tree / 'arch/x86_64/out/kernel.elf'); self._syms = syms
        if 'perfprof_table' not in syms: return None
        pointer = self.physical_words(syms['perfprof_table'][0] - KERNEL_VMA, 1)[0]
        if not pointer: return None
        physical = pointer - 0xFFFF800000000000
        head = self.physical_words(physical, 8)
        if head[0] != 0x31464F5250505850: raise ValueError('perfprof magic')
        size = head[1]; dump = self.work / 'perfprof.bin'
        self.q.cmd('pmemsave', {'val': physical, 'size': size, 'filename': str(dump)})
        for _ in range(100):
            if dump.exists() and dump.stat().st_size == size: break
            time.sleep(.02)
        data = dump.read_bytes(); dump.unlink()
        _, size, text_base, text_bytes, buckets, comms, cpus, sites = struct.unpack_from('<8Q', data, 0)
        o = 64
        def q64(n):
            nonlocal o; v = list(struct.unpack_from(f'<{n}Q', data, o)); o += 8 * n; return v
        snap = {'user': q64(cpus), 'kernel': q64(cpus), 'idle': q64(cpus), 'other': q64(cpus),
                'wait_ns': q64(buckets), 'hold_ns': q64(buckets), 'acquires': q64(buckets), 'contended': q64(buckets), 'hold_max_ns': q64(buckets)}
        comm = {}
        for i in range(comms):
            name, pid, samples = struct.unpack_from('<16sII', data, o + 24 * i)
            if samples: comm[(pid, name.split(b'\0')[0].decode('latin1'))] = samples
        o += 24 * comms
        snap['comm'] = comm
        snap['sites'] = {}
        for i in range(sites):
            caller, acquires, wait, hold, hold_max = struct.unpack_from('<5Q', data, o + 40 * i)
            if caller: snap['sites'][caller] = (acquires, wait, hold)
        o += 40 * sites
        snap['text'] = struct.unpack_from(f'<{text_bytes >> 4}I', data, o); snap['text_base'] = text_base
        snap['slide'] = text_base - (KERNEL_VMA + 0x100000)   # lock3b: KASLR slide (0 for kernels that record the unslid base)
        o += 4 * (text_bytes >> 4)
        snap['nobkl'] = list(struct.unpack_from(f'<{buckets}Q', data, o)) if len(data) >= o + 8 * buckets else [0] * buckets   # lock3b
        return snap

    def perfprof_report(self, a, b, top=30):
        """Difference of two perfprof() snapshots as a readable report."""
        import bisect
        from collections import Counter
        if not a or not b: return None
        syms = self._syms; funcs = sorted((v, s, n) for n, (v, s) in syms.items() if v >= KERNEL_VMA); addrs = [f[0] for f in funcs]
        slide = b.get('slide', 0)
        def sym(address):
            i = bisect.bisect_right(addrs, address - slide) - 1   # lock3b: unslid (KASLR)
            return funcs[i][2] if i >= 0 else '?'
        d = lambda k: [y - x for x, y in zip(a[k], b[k])]
        user, kernel, idle = sum(d('user')), sum(d('kernel')), sum(d('idle'))
        text = Counter()
        for i, (x, y) in enumerate(zip(a['text'], b['text'])):
            if y != x: text[sym(b['text_base'] + i * 16)] += y - x
        comm = Counter({k: v - a['comm'].get(k, 0) for k, v in b['comm'].items() if v - a['comm'].get(k, 0) > 0})
        bycomm = Counter()
        for (pid, name), v in comm.items(): bycomm[name] += v
        wait, hold, acq, cont = d('wait_ns'), d('hold_ns'), d('acquires'), d('contended')
        names = SYSCALLS
        def bname(i): return names.get(i, f'sys{i}') if i < 512 else {512: 'page_fault', 513: 'device_irq', 514: 'timer/other', 515: 'kthread'}.get(i, str(i))
        lock = sorted(range(len(wait)), key=lambda i: -(wait[i] + hold[i]))[:top]
        sites = []
        for caller, (n, w, h) in b.get('sites', {}).items():
            n0, w0, h0 = a.get('sites', {}).get(caller, (0, 0, 0))
            if n - n0: sites.append({'site': sym(caller), 'acquires': n - n0, 'wait_ms': round((w - w0) / 1e6, 1), 'hold_ms': round((h - h0) / 1e6, 1)})
        sites.sort(key=lambda s: -(s['hold_ms'] + s['wait_ms']))
        return {'samples': {'user': user, 'kernel': kernel, 'idle_tick': idle,
                            'per_cpu_user': d('user'), 'per_cpu_kernel': d('kernel')},
                'kernel_top': text.most_common(top), 'user_by_thread': bycomm.most_common(20),
                'bkl': [{'what': bname(i), 'acquires': acq[i], 'contended': cont[i], 'wait_ms': round(wait[i] / 1e6, 1), 'hold_ms': round(hold[i] / 1e6, 1),
                         'hold_max_ms_since_boot': round(b['hold_max_ns'][i] / 1e6, 1)} for i in lock if acq[i]],
                'bkl_total_ms': {'wait': round(sum(wait) / 1e6, 1), 'hold': round(sum(hold) / 1e6, 1), 'acquires': sum(acq)},
                'nobkl_calls': sorted(((bname(i), n) for i, n in enumerate(d('nobkl')) if n), key=lambda x: -x[1])[:20] if 'nobkl' in a and 'nobkl' in b else [],   # lock3b
                'bkl_taskless_sites': sites[:top]}

    def close(self, keep_overlay=False):
        self._sampling = False
        self._stop = True
        try: (self.work / 'marks.txt').write_text(''.join(f'{t:9.3f} {l}\n' for t, l in self.marks), encoding='utf-8', errors='replace')
        except OSError: pass
        if self.proc.poll() is None:
            try: self.q.cmd('quit')
            except Exception: pass
            try: self.proc.wait(30)
            except subprocess.TimeoutExpired: self.proc.kill(); self.proc.wait()
        self.q.close()
        try:
            if not keep_overlay: self.overlay.unlink(missing_ok=True)
        except OSError: pass
        try: self.frame.unlink(missing_ok=True)
        except OSError: pass
