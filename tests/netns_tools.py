"""Tools phase of tests/test_x64_netns.py (net3b): Debian's iproute2 and nftables (nettools_install.py, pinned) on a
copy of out/apps64.img, driven through the netwire agent (arch/x86_64/netwire_user.c, /sbin/init as root) over QEMU's
user network (the agent's UDP port and guest TCP 8080 forwarded from 127.0.0.1). The guest builds what podman and
docker build: two namespaces from `ip netns add`, a bridge, veth pairs (one peer created inside a namespace, one moved
and renamed), addresses and routes set with `ip netns exec`; then ping and TCP across the bridge, NAT out of a
namespace to a TCP server on the host (nft masquerade, through QEMU's slirp), DNAT of a published port from the host
and from the guest itself (nft prerouting/output), and teardown with `ip netns del` / `ip link del`."""
from pathlib import Path
import importlib.util
import shutil
import socket
import subprocess
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
results = []


def note(text): results.append(text); print('  ' + text, flush=True)


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


class Agent:
    def __init__(self, port): self.address = ('127.0.0.1', port)
    def rpc(self, text, timeout=40):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(timeout)
        try:
            s.sendto(text.encode(), self.address); return s.recvfrom(65535)[0].decode(errors='replace')
        finally: s.close()
    def run(self, command, want=0, seconds=30, contains=()):
        reply = self.rpc('RUN %d %s' % (seconds, command), timeout=seconds + 20)
        assert reply.startswith('EXIT '), (command, reply)
        status, _, output = reply[5:].partition('\n'); status = int(status)
        if want is not None: assert status == want, f'{command!r} exited {status}:\n{output}'
        for s in contains: assert s in output, f'{command!r} output missing {s!r}:\n{output}'
        return output
    def put(self, path, data):
        for k in range(0, len(data), 1800):
            reply = self.rpc(f'{"PUT" if not k else "PUTA"} {path} {data[k:k + 1800].hex()}'); assert reply == 'OK', (path, reply)


def echo_server(port, tag, stop, seen):
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(('127.0.0.1', port)); s.listen(4); s.settimeout(0.5)
    while not stop.is_set():
        try: c, peer = s.accept()
        except socket.timeout: continue
        seen.append(peer); c.settimeout(30)
        try:
            c.sendall(tag)
            while True:
                data = c.recv(65536)
                if not data: break
                c.sendall(data)
        except OSError: pass
        c.close()
    s.close()


def host_echo(port, size=65536):
    """connect to a forwarded guest port: the tag the server inside the namespace sends, then a verified echo"""
    c = socket.create_connection(('127.0.0.1', port), timeout=20); tag = c.recv(1)
    data = bytes((i * 131 + 7) & 255 for i in range(size)); c.sendall(data); c.shutdown(socket.SHUT_WR)
    got = b''
    while True:
        b = c.recv(65536)
        if not b: break
        got += b
    c.close(); return tag, got == data


NAT_RULES = '''table ip nat {
    chain pre {
        type nat hook prerouting priority dstnat; policy accept;
        iifname "eth0" tcp dport 8080 dnat to 10.88.0.2:80
    }
    chain out {
        type nat hook output priority -100; policy accept;
        ip daddr 10.0.2.15 tcp dport 8081 dnat to 10.88.0.2:80
    }
    chain post {
        type nat hook postrouting priority srcnat; policy accept;
        ip saddr 10.88.0.0/24 oifname "eth0" masquerade
    }
}
'''


def main(work, smp, port, qmp_port, net_cache=''):
    work = Path(work); work.mkdir(parents=True, exist_ok=True)
    zig = ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'
    for source, target in (('netwire_user.c', 'agent.elf'), ('netns_user.c', 'netns-user.elf')):
        subprocess.run([str(zig), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie', '-Wall', '-Wextra', '-Werror',
                        str(ROOT / 'arch/x86_64' / source), '-o', str(work / target)], check=True)
    disk = work / 'tools-disk.img'; shutil.copyfile(OUT / 'apps64.img', disk)
    fatput = load('tools_fatput', ROOT / 'userland/fatput.py')
    fatput.main(['fatput', str(disk), 'put', str(work / 'agent.elf'), 'sbin/init', 'put', str(work / 'netns-user.elf'), 'bin/netns64',
                 'put', str(ROOT / 'arch/x86_64/etc/hosts'), 'nexus/init-as-root'])
    nexus_paths = load('tools_paths', ROOT / 'tests/nexus_paths.py')
    nettools = load('tools_nettools', ROOT / 'arch/x86_64/nettools_install.py')
    assert nettools.install([str(disk), '--cache', net_cache or str(nexus_paths.cache('net')), '--report', str(work / 'install.json')]) == 0
    agent_port, dnat_port, nat_port = port, port + 1, port + 2
    stop, seen = threading.Event(), []
    server = threading.Thread(target=echo_server, args=(nat_port, b'N', stop, seen), daemon=True); server.start()
    serial = work / 'tools.log'; serial.unlink(missing_ok=True)
    qemu = subprocess.Popen([QEMU, '-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt', '-m', '768', '-smp', str(smp),
        '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-drive', f'file={disk},format=raw,if=ide',
        '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}',
        '-netdev', f'user,id=n0,hostfwd=udp:127.0.0.1:{agent_port}-:7001,hostfwd=tcp:127.0.0.1:{dnat_port}-:8080',
        '-device', 'e1000e,netdev=n0,mac=52:54:00:12:34:56', '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
        '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    def text(): return serial.read_text(errors='replace') if serial.exists() else ''
    g = Agent(agent_port)
    try:
        deadline = time.monotonic() + 180
        while 'NETWIRE AGENT READY' not in text():
            assert time.monotonic() < deadline and qemu.poll() is None, text()[-3000:]
            time.sleep(1)
        deadline = time.monotonic() + 60
        while 'DHCP lease' not in text():
            assert time.monotonic() < deadline, text()[-3000:]
            time.sleep(1)
        ip, nft = '/usr/bin/ip', '/usr/sbin/nft'
        # ---- namespaces, bridge, veth
        g.run(f'{ip} netns add ta'); g.run(f'{ip} netns add tb')
        g.run(f'{ip} netns list', contains=('ta', 'tb'))
        g.run(f'{ip} link add br0 type bridge'); g.run(f'{ip} addr add 10.88.0.1/24 dev br0'); g.run(f'{ip} link set br0 up')
        g.run(f'{ip} link add vta type veth peer name eth0 netns ta')
        g.run(f'{ip} link add vtb type veth peer name vtbp'); g.run(f'{ip} link set vtbp netns tb name eth0')
        for v in ('vta', 'vtb'): g.run(f'{ip} link set {v} master br0'); g.run(f'{ip} link set {v} up')
        for ns, addr in (('ta', '10.88.0.2'), ('tb', '10.88.0.3')):
            g.run(f'{ip} netns exec {ns} {ip} link set lo up')
            g.run(f'{ip} netns exec {ns} {ip} addr add {addr}/24 dev eth0'); g.run(f'{ip} netns exec {ns} {ip} link set eth0 up')
            g.run(f'{ip} netns exec {ns} {ip} route add default via 10.88.0.1')
        out = g.run(f'{ip} -d link show vta', contains=('master br0', 'veth'))
        assert 'link-netns' in out or 'link-netnsid' in out, out
        out = g.run(f'{ip} netns exec ta {ip} -o link show'); assert len([l for l in out.splitlines() if l.strip()]) == 2, out
        g.run(f'{ip} netns exec ta {ip} -4 addr show eth0', contains=('10.88.0.2/24',))
        g.run(f'{ip} netns exec ta {ip} route show', contains=('default via 10.88.0.1',))
        g.run(f'{ip} -d link show br0', contains=('bridge',))
        note('ip netns add/list, bridge, veth peer created in a namespace and one moved+renamed, master, addresses and routes via ip netns exec')
        g.run(f'{ip} netns exec ta /usr/bin/ping -c 2 -W 3 10.88.0.3', contains=('2 received',))
        g.run(f'{ip} netns exec tb /usr/bin/ping -c 2 -W 3 10.88.0.1', contains=('2 received',))
        g.run('/usr/bin/ping -c 2 -W 3 10.88.0.2', contains=('2 received',))
        assert g.rpc(f'SPAWN /usr/bin/ip netns exec tb /bin/netns64 serve 0.0.0.0 7700 1 B').startswith('PID ')
        time.sleep(1)
        g.run(f'{ip} netns exec ta /bin/netns64 connect 10.88.0.3 7700 1048576', contains=('CONNECT OK tag=B',), seconds=60)
        note('ping ta->tb, tb->host, host->ta; TCP 1 MiB ta->tb over the bridge (verified)')
        # ---- NAT out and DNAT in
        assert g.rpc('WRITE /proc/sys/net/ipv4/ip_forward 1') == 'OK'
        g.put('/run/nat.nft', NAT_RULES.encode())
        g.run(f'{nft} -f /run/nat.nft'); g.run(f'{nft} list ruleset', contains=('masquerade', 'dnat to 10.88.0.2:80'))
        g.run(f'{ip} netns exec ta /bin/netns64 connect 10.0.2.2 {nat_port} 262144', contains=('CONNECT OK tag=N',), seconds=60)
        conntrack = g.rpc('FILE /proc/net/nf_conntrack')
        assert '10.88.0.2' in conntrack, conntrack[:2000]
        note(f'NAT: TCP 256 KiB from namespace ta to a host server through slirp (masquerade, conntrack entry {"seen" if "10.88.0.2" in conntrack else "missing"})')
        assert g.rpc(f'SPAWN /usr/bin/ip netns exec ta /bin/netns64 serve 0.0.0.0 80 2 D').startswith('PID ')
        time.sleep(1)
        tag, ok = host_echo(dnat_port); assert tag == b'D' and ok, (tag, ok)
        g.run(f'/bin/netns64 connect 10.0.2.15 8081 65536', contains=('CONNECT OK tag=D',), seconds=60)
        note('DNAT: the host reached ta:80 through guest port 8080 (prerouting) and the guest itself through 10.0.2.15:8081 (output)')
        # ---- teardown
        g.run(f'{nft} flush ruleset'); assert g.rpc('WRITE /proc/sys/net/ipv4/ip_forward 0') == 'OK'
        g.run(f'{ip} netns del ta'); g.run(f'{ip} netns del tb')
        time.sleep(1)
        g.run(f'{ip} link show vta', want=None)
        out = g.run(f'{ip} -o link show')
        assert 'vta' not in out and 'vtb' not in out, out
        g.run(f'{ip} link del br0'); g.run(f'{ip} netns list', want=None)
        note('ip netns del: the namespaces went and took their veth peers along; bridge deleted')
        log = text()
        for bad in ('KERNEL_FAULT', 'USER_FAULT', '!KR:', '[64] FAIL'): assert bad not in log, (bad, log[-3000:])
    except BaseException:
        print(text()[-6000:]); raise
    finally:
        qemu.kill(); qemu.wait(); stop.set()
        disk.unlink(missing_ok=True)
    print('PASS netns tools: ' + '; '.join(results), flush=True)
