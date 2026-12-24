"""logind interactive authorization through the broker: nexus-logind (arch/x86_64/nexus_logind.c interactive_auth) asks
nexus-polkitd and shows Aurora's authentication dialog (aurora-app authenticate) in the caller's session, on an installed
Debian ext4 root.

    python -I tests/test_aurora_logind_auth.py WORK --base BASE [--accel auto|whpx|tcg] [--smp 2] [--qmp-port 4841]
           [--hook-port 9241] [--nbd-port 9242]

BASE: an installed Debian base (test_x64_services.py --keep-installed), used read only through a qcow2 overlay into which
this tree's services (sysinstall.py services --aurora --tests: nexus-logind, nexus-polkitd, pkexec, Aurora, logind-test)
are staged. Root holds a "shutdown" block inhibitor, so the desktop user (an administrator) may power off only with an
administrator's authentication (org.freedesktop.login1.*-ignore-inhibit, auth_admin):
  CanPowerOff answers "challenge"; PowerOff(interactive=false) is refused (OperationInhibited) without a dialog;
  Reboot(interactive=true): the genuine dialog appears (the secure attention key's connect check names the action),
          Esc -> AccessDenied, nothing happens;
  PowerOff(interactive=true): a wrong password keeps the dialog, the right one -> logind re-checks it with the broker and
          the desktop shuts down (Aurora's shutdown, the VM powers off).
Result: WORK/result.json.
"""
from pathlib import Path
import argparse
import json
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import pkg_vm  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--base', type=Path, default=nexus_paths.file('NEXUS_PKG_BASE', nexus_paths.runs('pkgbase') / 'installed.qcow2'))
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg')); ap.add_argument('--smp', type=int, default=2)
ap.add_argument('--qmp-port', type=int, default=4841); ap.add_argument('--hook-port', type=int, default=9241)
ap.add_argument('--nbd-port', type=int, default=9242)
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
results = {'test': 'aurora_logind_auth', 'checks': [], 'passed': False}
NPW = pkg_vm.TEST_PASSWORD

HOOK_RUNNER = '''#!/bin/sh
rm -f /run/test-hook.sh
if wget -q -T 5 -t 1 -O /run/test-hook.sh http://10.0.2.2:@PORT@/hook.sh 2>/dev/null && [ -s /run/test-hook.sh ]; then
    echo "TEST-HOOK running"; sh /run/test-hook.sh; echo "TEST-HOOK finished status=$?"
fi
cat /proc/sys/kernel/random/boot_id > /run/test-hook.done
'''
HOOK = r'''PATH=/usr/sbin:/usr/bin:/sbin:/bin
H=http://10.0.2.2:@PORT@
ok() { echo "LOGINDAUTH $1 PASS ${2:-}"; }
bad() { echo "LOGINDAUTH $1 FAIL ${2:-}"; }
check() { name=$1; shift; if "$@" >/tmp/la.out 2>&1; then ok "$name" "$(tail -c 300 /tmp/la.out | tr '\n' ' ')"; else bad "$name" "$(tail -c 600 /tmp/la.out | tr '\n' ' ')"; fi; }
event() { for i in 1 2 3 4 5; do wget -q -T 10 -t 1 -O /dev/null --post-data=x "$H/event/$1" && return 0; sleep 1; done; true; }
gate() { i=0; while ! wget -q -O /dev/null "$H/gate/$1" 2>/dev/null; do i=$((i + 1)); [ $i -gt 3600 ] && return 1; sleep 1; done; }
as_nexus() { setpriv --reuid=1000 --regid=1000 --init-groups env HOME=/home/nexus USER=nexus XDG_RUNTIME_DIR=/run/user/1000 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus "$@"; }
LT=/usr/lib/nexus/tests/logind-test
do_broker() { /usr/libexec/nexus-polkitd > /tmp/polkitd.log 2>&1 & i=0; while [ ! -S /run/nexus-polkit.sock ] && [ $i -lt 20 ]; do sleep 1; i=$((i + 1)); done; [ -S /run/nexus-polkit.sock ]; }
do_admin() { getent group sudo | grep -qw nexus || usermod -aG sudo nexus; id nexus | grep -q sudo; }
do_inhibit() { $LT inhibit shutdown block 900 > /tmp/inhibit.out 2>&1 & sleep 3; grep -q 'LT inhibit' /tmp/inhibit.out || cat /tmp/inhibit.out; $LT list | grep -i inhib; true; }
do_can() { as_nexus $LT can | tee /dev/stderr | grep -E 'CanPowerOff.*challenge'; }
do_noninteractive() { as_nexus $LT call PowerOff b:false | tee /dev/stderr | grep -E 'OperationInhibited|InteractiveAuthorizationRequired'; }
do_cancelled() { cat /tmp/c1.out; grep -q 'AccessDenied' /tmp/c1.out; }
tail -q -n +1 -F /tmp/c1.out /tmp/c2.out 2>/dev/null &
check broker-started do_broker
check nexus-is-admin do_admin
check root-block-inhibitor do_inhibit
event ready
gate login
check canpoweroff-is-challenge do_can
check non-interactive-refused-without-dialog do_noninteractive
( as_nexus $LT call Reboot b:true > /tmp/c1.out 2>&1; echo "rc $?" >> /tmp/c1.out ) &
event dialog1
gate dialog1-done
sleep 3
check cancelled-dialog-access-denied do_cancelled
( as_nexus $LT call PowerOff b:true > /tmp/c2.out 2>&1; echo "rc $?" >> /tmp/c2.out ) &
event dialog2
gate dialog2-done
sleep 30
echo "LOGINDAUTH DONE (no power-off happened)"
'''


def check(name, ok, detail=''):
    results['checks'].append({'check': name, 'ok': bool(ok), 'detail': str(detail)[:800]})
    print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)
    return ok


def wait_event(server, vm, name, seconds=900):
    end = time.time() + seconds
    while time.time() < end and vm.proc.poll() is None:
        if any(event == name for _, event, _ in server.events): return True
        time.sleep(1)
    return False


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds)
    except (TimeoutError, AssertionError): return None


server = vm = None
try:
    base = args.base.resolve()
    if not base.is_file(): raise SystemExit('no base image ' + str(base))
    def stage(fs):
        pkg_vm.refresh_services(fs)   # this tree's logind, broker, pkexec, Aurora, logind-test
        pkg_vm.put(fs, '/usr/lib/nexus/tests/test-hook', HOOK_RUNNER.replace('@PORT@', str(args.hook_port)), 0o755)
        pkg_vm.put(fs, '/nexus/desktop.args', '--aurora\n/usr/lib/nexus/tests/svctest-wait\n')
        pkg_vm.put(fs, '/usr/libexec/nexus-polkitd', (ROOT / 'arch/x86_64/out/nexus-polkitd.elf').read_bytes(), 0o755)
    print('stage overlay: %d blocks' % pkg_vm.edit_overlay(base, WORK / 'stage.qcow2', stage, nbd_port=args.nbd_port), flush=True)
    server = pkg_vm.HookServer(HOOK.replace('@PORT@', str(args.hook_port)), {}, WORK / 'uploads', None, port=args.hook_port)
    vm = pkg_vm.Vm(WORK, WORK / 'stage.qcow2', args.qmp_port, tag='logindauth', accel=args.accel, smp=args.smp, memory='2048')
    vm.wait(r'\[64\] AURORA GREETER reason=boot user=nexus', 0, 900)
    check('hook: broker up, nexus admin, root block inhibitor (event ready)', wait_event(server, vm, 'ready', 600), re.findall(r'LOGINDAUTH [^\n]*', vm.text())[-4:])
    time.sleep(2); mark = len(vm.text()); vm.type(NPW); time.sleep(.3); vm.tap('ret')
    check('greeter: nexus signs in', seen(vm, r'\[64\] AURORA UNLOCKED user=nexus', mark, 60)); time.sleep(2); server.open_gate('login')
    if wait_event(server, vm, 'dialog1', 300):
        d = seen(vm, r'\[64\] AURORA SAK dialog connected pid=\d+ action=(\S+)', 0, 60)
        check('Reboot(interactive): logind shows the genuine dialog for org.freedesktop.login1.reboot-ignore-inhibit', d and d.group(1) == 'org.freedesktop.login1.reboot-ignore-inhibit', d and d.group(0))
        seen(vm, r'\[64\] AURORA WINDOW app=nexus.authenticate', 0, 30); time.sleep(2); vm.shot('dialog1')
        mark = len(vm.text()); vm.tap('esc'); time.sleep(3)
        check('Esc closes the dialog and nothing shuts down', 'AURORA SHUTDOWN' not in vm.text()[mark:] and vm.proc.poll() is None)
        server.open_gate('dialog1-done')
    if wait_event(server, vm, 'dialog2', 300):
        mark0 = len(vm.text())
        d = seen(vm, r'\[64\] AURORA SAK dialog connected pid=\d+ action=(org.freedesktop.login1.power-off\S*)', 0, 60)
        check('PowerOff(interactive): the dialog for org.freedesktop.login1.power-off-ignore-inhibit', d and d.group(1) == 'org.freedesktop.login1.power-off-ignore-inhibit', d and d.group(0))
        time.sleep(3); vm.shot('dialog2')
        mark = len(vm.text()); vm.type('wrong-password-9'); vm.tap('ret'); time.sleep(6)
        check('a wrong password does not power off', 'AURORA SHUTDOWN' not in vm.text()[mark:] and vm.proc.poll() is None)
        mark = len(vm.text()); vm.type(NPW); vm.tap('ret')
        sd = seen(vm, r'\[64\] AURORA (SHUTDOWN[^\n]*|POWER[^\n]*off[^\n]*)', mark, 120)
        check('the right password: logind re-checks it with the broker and the desktop shuts down', sd, vm.text()[mark:][-1500:])
        server.open_gate('dialog2-done')
        end = time.time() + 180
        while vm.proc.poll() is None and time.time() < end: time.sleep(1)
        check('the machine powered off', vm.proc.poll() is not None, 'still running')
    log = vm.text()
    for line in re.findall(r'LOGINDAUTH (\S+) (PASS|FAIL)([^\n]*)', log): check('hook: ' + line[0], line[1] == 'PASS', line[2])
    check('no typed password appears in the log', all(pw not in log for pw in (NPW, 'wrong-password-9')))
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
    if vm:
        try: vm.shot('failure')
        except Exception: pass
finally:
    if vm: vm.close()
    if server: server.close()
    for name in ('stage.qcow2', 'overlay.qcow2'): (WORK / name).unlink(missing_ok=True)
results['passed'] = bool(results['checks']) and all(c['ok'] for c in results['checks'])
(WORK / 'result.json').write_text(json.dumps(results, indent=1))
print('RESULT', 'PASS' if results['passed'] else 'FAIL', len(results['checks']), 'checks', flush=True)
sys.exit(0 if results['passed'] else 1)
