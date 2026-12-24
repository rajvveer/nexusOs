"""Sample the guest CPUs' RIPs through a QEMU HMP monitor (tcp) and print a symbol histogram.
usage: python -I tests/conformance/sample.py PORT KERNEL_ELF [samples=60] [interval=0.25]"""
import collections
import re
import socket
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ksym import Symbols   # noqa: E402

port = int(sys.argv[1]); syms = Symbols(sys.argv[2])
count = int(sys.argv[3]) if len(sys.argv) > 3 else 60
interval = float(sys.argv[4]) if len(sys.argv) > 4 else 0.25
s = socket.create_connection(('127.0.0.1', port), timeout=10)


def command(text):
    s.sendall(text.encode() + b'\n')
    buf = b''
    end = time.time() + 5
    while time.time() < end:
        try:
            chunk = s.recv(65536)
        except socket.timeout:
            break
        buf += chunk
        if buf.rstrip().endswith(b'(qemu)'):
            break
    return buf.decode('latin-1')


command('')
hist = collections.Counter(); kernel = user = 0
for _ in range(count):
    out = command('info registers -a')
    for rip in re.findall(r'RIP=([0-9a-f]{16})', out):
        a = int(rip, 16)
        if a >= 0xFFFF800000000000:
            kernel += 1; hist[syms.name(a).split('+')[0]] += 1
        else:
            user += 1
    time.sleep(interval)
print(f'samples: kernel {kernel}, user {user}')
for name, n in hist.most_common(25):
    print(f'{n:5d} {name}')
