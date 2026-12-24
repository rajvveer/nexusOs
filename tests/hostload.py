"""Host load recorder for performance runs (lock3b, wave 3b): a background thread samples the host's CPU busy % every
`interval` seconds (GetSystemTimes) and lists the other QEMU processes (other agents' VMs, the user's emulator: their
-smp counts; never touched), so every measurement carries the load it was taken under.

    load = HostLoad(); load.start(); ...; mark = load.mark(); ...; load.summary(mark)  -> {'mean_pct', 'max_pct', 'samples', ...}
"""
import ctypes
import os
import re
import subprocess
import threading
import time
from ctypes import wintypes
from pathlib import Path


def _times():
    i, k, u = wintypes.FILETIME(), wintypes.FILETIME(), wintypes.FILETIME()
    ctypes.windll.kernel32.GetSystemTimes(ctypes.byref(i), ctypes.byref(k), ctypes.byref(u))
    v = lambda t: (t.dwHighDateTime << 32) | t.dwLowDateTime
    return v(i), v(k), v(u)


def other_vms(exclude=''):
    """-smp counts of the QEMU processes on the host whose command line does not contain `exclude` ('none' if there are none)."""
    try:
        out = subprocess.run(['powershell', '-NoProfile', '-Command',
                              "Get-CimInstance Win32_Process -Filter \"Name='qemu-system-x86_64.exe'\" | ForEach-Object { $_.CommandLine }"],
                             capture_output=True, text=True, timeout=30).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    vms = [m.group(1) if (m := re.search(r'-smp\s+(\S+)', line)) else '1' for line in out.splitlines()
           if line.strip() and not (exclude and exclude in line)]
    return ','.join(vms) if vms else 'none'


QUIET_FILE = Path(r'D:\nexustest\wave3\QUIET_HOST.txt')


def quiet_owner():
    """The owner named on the quiet file's first line ("owner=NAME": that agent alone may run VMs), '' for none."""
    try: first = QUIET_FILE.read_text(errors='replace').splitlines()[0].strip()
    except (OSError, IndexError): return ''
    return first[6:].strip() if first.startswith('owner=') else ''


def quiet_window():
    """True while the lead's quiet-host window is on (no new VM may start, no numbers may be taken) - unless the window
    is granted to this agent (first line "owner=NAME" and env NEXUS_QUIET_OWNER=NAME)."""
    if not QUIET_FILE.exists(): return False
    me = os.environ.get('NEXUS_QUIET_OWNER', '')
    return not (me and quiet_owner() == me)


class HostLoad:
    def __init__(self, interval=2.0):
        self.interval = interval; self.samples = []; self._stop = False; self._thread = None

    def start(self):
        def run():
            last = _times()
            while not self._stop:
                time.sleep(self.interval)
                now = _times(); idle, total = now[0] - last[0], (now[1] - last[1]) + (now[2] - last[2]); last = now
                if total: self.samples.append((time.perf_counter(), 100.0 * (1 - idle / total)))
        self._thread = threading.Thread(target=run, daemon=True); self._thread.start(); return self

    def mark(self): return time.perf_counter()

    def summary(self, since=0.0, until=None, exclude=''):
        rows = [v for t, v in self.samples if t >= since and (until is None or t <= until)]
        out = {'samples': len(rows), 'mean_pct': round(sum(rows) / len(rows), 1) if rows else None,
               'max_pct': round(max(rows), 1) if rows else None, 'quiet_window': quiet_window(), 'quiet_owner': quiet_owner()}
        if exclude is not None: out['other_vms_smp'] = other_vms(exclude)
        return out

    def stop(self):
        self._stop = True
        if self._thread: self._thread.join(self.interval + 1)
