"""Cross-build the Linux Test Project (release tarball, configured with zig cc for x86_64-linux-gnu) for NexusOS.
usage: python -I tests/conformance/build_ltp.py LTP_SRC OUT_DIR [group ...]
Groups: syscalls mm ipc fs sched timers pty (directories under testcases/kernel). Writes OUT_DIR/bin/<test>,
OUT_DIR/runtest/<group> (copied) and OUT_DIR/build-report.txt (targets that did not build)."""
import concurrent.futures, re, shutil, subprocess, sys
from pathlib import Path
src, out = Path(sys.argv[1]), Path(sys.argv[2])
groups = sys.argv[3:] or ['syscalls', 'mm', 'ipc', 'fs', 'sched', 'timers', 'pty']
DIRS = {'syscalls': ['testcases/kernel/syscalls'], 'mm': ['testcases/kernel/mem'], 'ipc': ['testcases/kernel/ipc'],
        'fs': ['testcases/kernel/fs'], 'sched': ['testcases/kernel/sched'], 'timers': ['testcases/kernel/timers'],
        'pty': ['testcases/kernel/pty']}
RUNTEST = {'syscalls': ['syscalls'], 'mm': ['mm'], 'ipc': ['ipc'], 'fs': ['fs', 'fs_perms_simple'], 'sched': ['sched'],
           'timers': ['timers'], 'pty': ['pty']}
zig = str(Path(__file__).resolve().parents[2] / 'tools' / 'zig-x86_64-windows-0.15.2' / 'zig.exe')   # this tree's zig
base = [zig, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', '-w', '-fno-strict-aliasing', '-D_GNU_SOURCE',
        '-I' + str(src / 'include'), '-I' + str(src / 'include/old')]
obj = out / 'obj'; binary = out / 'bin'
for d in (obj, binary, out / 'runtest'): d.mkdir(parents=True, exist_ok=True)
(src / 'lib/ltp-version.h').write_text('#define LTP_VERSION "20260930"\n')
def run(args):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    return r.returncode, (r.stderr or '')[-2500:]
def compile_set(files, name, extra):
    objs = []
    for f in files:
        o = obj / (name + '__' + f.stem + '.o')
        code, err = run([*base, *extra, '-c', f, '-o', o])
        if code: print('LIB FAIL', f, err.splitlines()[-1] if err else ''); continue
        objs.append(o)
    return objs
libltp = compile_set(sorted((src / 'lib').glob('*.c')), 'libltp', ['-I' + str(src / 'lib'), '-DLTPLIB'])
libs = {d.name: compile_set(sorted(d.glob('*.c')), 'lib' + d.name, ['-I' + str(d)]) for d in sorted((src / 'libs').iterdir()) if d.is_dir()}
mem_lib = compile_set(sorted((src / 'testcases/kernel/mem/lib').glob('*.c')), 'libmem', ['-I' + str(src / 'testcases/kernel/mem/include')]) \
    if (src / 'testcases/kernel/mem/lib').exists() else []
def entry(text): return re.search(r'\bmain\s*\(', text) or re.search(r'struct\s+tst_test\s+test\s*=', text)
jobs = []
for group in groups:
    for top in DIRS[group]:
        for makefile in sorted((src / top).rglob('Makefile')):
            d = makefile.parent; mk = makefile.read_text(errors='replace')
            sources = sorted(d.glob('*.c'))
            if not sources: continue
            texts = {f: f.read_text(errors='replace') for f in sources}
            mains = [f for f in sources if entry(texts[f])]
            helpers = [f for f in sources if f not in mains]
            ltplibs = []
            for m in re.finditer(r'LTPLIBS\s*[+:]?=\s*(.*)', mk): ltplibs += m.group(1).split()
            extra_objs = [o for l in ltplibs for o in libs.get(l, [])]
            if 'kernel/mem' in str(d): extra_objs += mem_lib
            incs = ['-I' + str(d), '-I' + str(src / 'testcases/kernel/syscalls/utils'), '-I' + str(src / 'testcases/kernel/include'),
                    '-I' + str(src / 'testcases/kernel/mem/include'), '-I' + str(d.parent)]
            libs_l = []
            for m in re.finditer(r'LDLIBS\s*\+?=\s*(.*)', mk): libs_l += [x for x in m.group(1).split() if x.startswith('-l') and x in ('-lpthread', '-lrt', '-lm', '-ldl', '-lutil')]
            variants = [('', [])]
            if 'newer_64.mk' in mk: variants.append(('_64', ['-DTST_USE_NEWER64_SYSCALL=1']))
            if 'compat_16.mk' in mk: variants.append(('_16', ['-DTST_USE_COMPAT16_SYSCALL=1']))
            for f in mains:
                for suffix, defs in variants:
                    jobs.append((f, f.stem + suffix, defs, incs, helpers, extra_objs, libs_l))
def build(job):
    f, name, defs, incs, helpers, extra_objs, libs_l = job
    code, err = run([*base, *defs, *incs, f, *helpers, *extra_objs, *libltp, '-lpthread', '-lrt', '-lm', *libs_l, '-s', '-o', binary / name])
    return name, code, err
failed = []
with concurrent.futures.ThreadPoolExecutor(4) as pool:
    for name, code, err in pool.map(build, jobs):
        if code: failed.append((name, (err.strip().splitlines() or [''])[-1]))
for group in groups:
    for r in RUNTEST[group]:
        if (src / 'runtest' / r).exists(): shutil.copyfile(src / 'runtest' / r, out / 'runtest' / r)
(out / 'build-report.txt').write_text('\n'.join(f'{n}: {e}' for n, e in failed) + '\n')
print(f'built {len(jobs) - len(failed)} of {len(jobs)} targets; {len(failed)} failed (build-report.txt)')
