"""Network namespaces (net3b, wave 3b): every namespace its own network stack, veth pairs, bridges, forwarding/NAT.

    python -I tests/test_x64_netns.py WORK [--phase core|tools|all] [--smp 1,2] [--qmp-port 4890] [--port 9290]
                                      [--net-cache DIR (Debian network tools debs; default NEXUS_NET_CACHE)]

core  - the kernel campaign /nexus/test-netns runs arch/x86_64/netns_user.c (/bin/netns64) as root: a new namespace's
        lo, the same port in three namespaces, a bridge + veth pairs over raw rtnetlink (peer created in a namespace,
        a link moved and renamed), ping and verified 1 MiB TCP / UDP both ways, routing between namespaces through the
        host only with ip_forward, per-namespace sysctls, a socket keeping its namespace,
        permissions (a user namespace's root manages only its own namespace) and hostile netlink input, Android's
        network shadow, io_uring workers, 40 namespaces created and destroyed; the kernel then checks that every page came back. On 1 and 2 CPUs.
tools - Debian's iproute2/nftables on the disk (nettools_install.py) driven through the netwire agent over QEMU's user
        network: `ip netns add/exec`, `ip link add ... type veth peer ... netns`, `ip link add br0 type bridge`,
        `ip link set X master br0`, addresses and routes inside namespaces, NAT out through the host (nft masquerade,
        a TCP server on the host reached from a namespace via QEMU's slirp) and DNAT of a published port (the host
        connects to a forwarded guest port that nft sends into a namespace), then teardown with `ip netns del`.
The disk is a private copy; nothing is left behind."""
from pathlib import Path
import importlib.util
import shutil
import socket
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
argv = list(sys.argv[1:])
def option(name, default):
    if name in argv: i = argv.index(name); value = argv[i + 1]; del argv[i:i + 2]; return value
    return default
PHASE = option('--phase', 'all')
SMPS = [int(s) for s in option('--smp', '1,2').split(',')]
QMP_PORT = int(option('--qmp-port', '4890'))
PORT = int(option('--port', '9290'))
NET_CACHE = option('--net-cache', '')
WORK = Path(argv[0]) if argv else nexus_paths.runs('netns')
WORK.mkdir(parents=True, exist_ok=True)
ACCEL = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt']


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


fatput = load('netns_fatput', ROOT / 'userland/fatput.py')
CORE_EXPECT = ['a new namespace has only lo', 'port 7200 bound in three namespaces', 'bridge nbr0 + veth pairs',
               'ping A->B over the bridge', 'TCP 1 MiB streams verified', 'A->C routed by the host only with ip_forward=1',
               'deleting vc0 deleted', 'a socket passed out of a namespace',
               'a user namespace\'s root manages', 'network shadow changes nothing', 'an io_uring worker thread works', '40 namespaces', 'an nsfs bind mount pins', 'NETNS ALL PASSED', 'NETNS CAMPAIGN PASSED']
# faults, and the debug kernel's reports (lockdep, KDEBUG_IO_OWNED, memdebug, watchdog: stab3)
BAD = ('[64] FAIL', 'KERNEL_FAULT', 'USER_FAULT', '!KR:', 'KDEBUG BUG', '[64] KMEMLEAK', '[64] WATCHDOG:', 'soft lockup', 'hung task')


def core():
    zig = ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'   # the campaign program of this tree (as build.py builds it)
    subprocess.run([str(zig), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie', '-Wall', '-Wextra', '-Werror',
                    str(ROOT / 'arch/x86_64/netns_user.c'), '-o', str(WORK / 'netns-user.elf')], check=True)
    for smp in SMPS:
        tag = f'core-smp{smp}'
        disk = WORK / (tag + '-disk.img'); shutil.copyfile(OUT / 'apps64.img', disk)
        marker = WORK / 'marker'; marker.write_bytes(b'1')
        fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-netns', 'put', str(WORK / 'netns-user.elf'), 'bin/netns64'])
        serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
        command = [QEMU, *ACCEL, '-m', '512', '-smp', str(smp),
                   '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-drive', f'file={disk},format=raw,if=ide',
                   '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
                   '-netdev', 'user,id=n0', '-device', 'e1000e,netdev=n0', '-qmp', f'tcp:127.0.0.1:{QMP_PORT},server=on,wait=off',
                   '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
        started = time.monotonic()
        p = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            out = p.communicate(timeout=600)[0]
        except subprocess.TimeoutExpired:
            p.kill(); out = p.communicate()[0]
            disk.unlink(missing_ok=True)
            raise AssertionError(f'{tag}: timed out\n' + serial.read_text(errors='replace')[-4000:])
        log = serial.read_text(errors='replace'); disk.unlink(missing_ok=True); marker.unlink(missing_ok=True)
        for line in log.splitlines():
            if 'NETNS' in line or 'FAIL' in line or 'FAULT' in line or 'KDEBUG BUG' in line or 'WATCHDOG:' in line: print(' ', line)
        assert p.returncode == 33, (tag, p.returncode, out[-2000:], log[-4000:])
        for bad in BAD:
            assert bad not in log, (tag, bad, log[-4000:])
        for t in CORE_EXPECT:
            assert t in log, (tag, 'missing: ' + t, log[-4000:])
        print(f'PASS {tag} in {time.monotonic() - started:.1f} s', flush=True)


if __name__ == '__main__':
    if PHASE in ('core', 'all'): core()
    if PHASE in ('tools', 'all'):
        tools = load('netns_tools', ROOT / 'tests/netns_tools.py'); tools.main(WORK, SMPS[-1], PORT, QMP_PORT, NET_CACHE)
    print(f'PASS network namespaces ({PHASE}): ' + ('core campaign on ' + ','.join(map(str, SMPS)) + ' CPU' if PHASE != 'tools' else '') +
          ('; iproute2/nftables tools, NAT and DNAT' if PHASE != 'core' else ''))
