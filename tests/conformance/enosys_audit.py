"""Static ENOSYS audit of native_dispatch (kabi3): which x86-64 syscall numbers 0..462 have a case label in kernel.c's
native_dispatch switch, and which reach the default (ENOSYS). Usage: python -I tests/conformance/enosys_audit.py TREE"""
import re, sys
from pathlib import Path
tree = Path(sys.argv[1])
names = {}
hdr = tree / 'tools/zig-x86_64-windows-0.15.2/lib/libc/include/x86-linux-any/asm/unistd_64.h'
for m in re.finditer(r'#define __NR_(\w+)\s+(\d+)', hdr.read_text()):
    names[int(m.group(2))] = m.group(1)
src = (tree / 'arch/x86_64/kernel.c').read_text(encoding='utf-8')
start = src.index('struct registers* native_dispatch(struct registers* r) {')
end = src.index('struct registers* native_syscall_finish(')
body = src[start:end]
sw = body.index('else switch (r->rax) {')
cases = set(int(x) for x in re.findall(r'case (\d+):', body[sw:]))
missing = [n for n in range(0, 463) if n in names and n not in cases]
for n in missing: print(n, names[n])
print('handled', len([n for n in names if n in cases and n < 463]), 'missing', len(missing))
