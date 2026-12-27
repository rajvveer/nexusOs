"""Measure local Ghost Live commands in a fresh, offline, hidden Fork demo.

python -I -B -u tests/test_nexus_ghost_live_boot.py WORK (--kit KIT | --runtime LAB) [--tcg]
"""
import argparse
from contextlib import ExitStack
from pathlib import Path
import shutil
from statistics import median
import sys
import threading
import time
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qmp_local

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('work', type=Path)
source = parser.add_mutually_exclusive_group(required=True)
source.add_argument('--kit', type=Path)
source.add_argument('--runtime', type=Path)
parser.add_argument('--tcg', action='store_true')
args = parser.parse_args()
root = (args.kit or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(root / 'arch/x86_64'))
import nexus_fork as fork
import nexus_ghost as ghost
import nexus_ghost_guide as guide
import nexus_ghost_preview as preview

work = args.work.resolve()
work.mkdir(mode=0o700, parents=True, exist_ok=True)
library = work / 'library'
library.mkdir(mode=0o700)
store = fork.Store(library, args.runtime)


def exercise(qmp, proc, log, bridge, answer):
    events = []
    idle = threading.Event()
    current = None
    approved = None

    def emit(event):
        events.append(event)
        if event.get('type') == 'status' and event.get('busy') is False:
            idle.set()

    def console():
        if answer.called:
            raise AssertionError('Local Live command invoked a model')
        text = log.read_text(errors='replace') if log.exists() else ''
        if 'AURORA READER SAVED' in text:
            raise AssertionError('An app shortcut changed the screen reader')
        if 'KERNEL_FAULT' in text or 'USER_FAULT' in text:
            raise AssertionError('Guest fault\n' + text[-2000:])
        return text

    def wait(marker, offset=0, seconds=30, interval=.1):
        deadline = time.perf_counter() + seconds
        while True:
            text = console()
            if marker in text[offset:]:
                return time.perf_counter()
            if proc.poll() is not None or time.perf_counter() >= deadline:
                raise AssertionError(f'Missing {marker}, Live events {events[-5:]}\n{text[-2000:]}')
            time.sleep(interval)

    def shot(label):
        time.sleep(.7)
        path = work / (label + '.png')
        qmp.command('screendump', {'filename': str(path), 'format': 'png'})
        return guide.dimensions(path.read_bytes())

    def check_terminal(target):
        x, y = target['x'], target['y']
        assert type(x) is int and type(y) is int and 0 <= x < size[0] and 0 <= y < size[1]
        # The demo window starts at (60, 84) independently of desktop resolution.
        assert abs(x - 761) <= 30 and abs(y - 110) <= 30, (x, y)
        return x, y

    def review(image, step, cancel):
        nonlocal approved
        assert current == 'click Terminal' and approved is None, (current, step)
        assert not cancel.is_set() and guide.dimensions(image) == size
        assert step['action'] == 'click' and step.keys() == {'action', 'reason', 'x', 'y'}, step
        approved = check_terminal(step)
        return 'apply'

    def run(prompt, marker=None, *, voice=False):
        nonlocal current
        current = prompt
        events.clear()
        idle.clear()
        offset = len(console())
        request = dict(type='voice', fast=True) if voice else dict(type='run', prompt=prompt, fast=True)
        begin = time.perf_counter()
        session.submit(request)
        # Read the new guest marker before waiting for UI status or window paint.
        elapsed = (wait(marker, offset, interval=.003) - begin) * 1000 if marker else None
        assert idle.wait(20), (prompt, events[-5:])
        console()
        current = None
        if marker:
            label = 'voice ' + prompt if voice else prompt
            print(f'PASS {label} -> {marker} in {elapsed:.1f} ms')
        return offset, elapsed

    def launch(prompt, app, *, voice=False):
        offset, _ = run(prompt, 'AURORA APP OPEN app=' + app + ' ', voice=voice)
        wait('AURORA WINDOW app=nexus.' + app + ' ', offset, seconds=20)
        shot('voice-' + app if voice else app)
        offset = len(console())
        qmp.command('human-monitor-command', {'command-line': 'sendkey alt-f4 50'})
        wait(f'AURORA APP CLOSED app={app} status=0', offset)
        time.sleep(.5)

    wait('AURORA READY', seconds=150)
    wait('FORK READY')
    wait('AURORA WINDOW app=nexus.fork ')
    size = shot('demo')
    print('PASS demo frame', size)

    with patch.object(preview, 'review', review):
        import nexus_ghost_live as live
        session = live.LiveSession(bridge, emit, apps=profile.get('live_apps') is True,
                                   chrome=profile.get('chrome') is True)
        try:
            offset, _ = run('Terminal kaha hai')
            points = [event for event in events if event.get('type') == 'point']
            assert points, events
            assert (points[-1]['width'], points[-1]['height']) == size
            target = check_terminal(points[-1])
            assert 'AURORA APP OPEN' not in console()[offset:], 'Point sent input'
            print('PASS Terminal point', target)
            launch('click Terminal', 'shell')  # Fork starts its project shell, titled Terminal.
            assert approved is not None, 'Terminal opened without review'
            print('PASS reviewed Terminal click', approved)

            samples = []
            for number in (2, 1) * 3:
                _, elapsed = run(f'workspace {number}', f'AURORA WORKSPACE {number}')
                samples.append(elapsed)
                time.sleep(.25)
            print(f'PASS {len(samples)} workspace switches, median {median(samples):.1f} ms, '
                  f'range {min(samples):.1f}-{max(samples):.1f} ms')

            launch('calculator kholo', 'calculator')
            launch('notes kholo', 'notes')
            launch('open task manager', 'monitor')
            # A final transcript alone, without a high-confidence on_command callback.
            with patch.object(live, 'dictate', return_value='open task manager') as dictate, \
                    patch.object(live, 'review') as voice_review:
                launch('open task manager', 'monitor', voice=True)
                dictate.assert_called_once()
                voice_review.assert_not_called()
                assert not any(event.get('type') == 'draft' for event in events), events
            for app in ('files', 'calendar', 'paint', 'settings', 'help', 'about', 'photos', 'terminal'):
                launch('open ' + app, app)
            if session.chrome:
                with patch.object(live, 'dictate', return_value='open chrome'), \
                        patch.object(live, 'review') as browser_review:
                    offset, _ = run('open chrome', 'AURORA LAUNCH app=chrome pid=', voice=True)
                    browser_review.assert_not_called()
                    assert not any(event.get('type') == 'draft' for event in events), events
                    wait('AURORA WINDOW app=google-chrome ', offset, seconds=120)
                    time.sleep(2)
                    shot('voice-chrome')
                    print('PASS Chrome window opened on voice request')
                    qmp.command('human-monitor-command', {'command-line': 'sendkey alt-f4 50'})
                    time.sleep(1)
        finally:
            session.close()

    offset = len(console())
    qmp.command('system_powerdown')
    wait('AURORA POWER dialog open', offset)
    time.sleep(.7)
    qmp.command('system_powerdown')
    assert proc.wait(timeout=90) == 33
    wait('DESKTOP EXIT status=0', offset)
    print('PASS clean shutdown without model requests')


store.demo('Demo')
assert store.list()[0]['ghost']
with store.use('Demo') as (_, _, profile):
    assert profile.get('live_apps') is True
monitor = qmp_local.QmpMonitor(work, timeout=15)
original_start = ghost.Bridge.start
captured = []


def capture(bridge):
    answer = patches.enter_context(patch.object(bridge.model, 'answer',
                                               side_effect=AssertionError('Unexpected model call')))
    original_start(bridge)
    captured.append((bridge, answer))


with ExitStack() as patches:
    patches.enter_context(patch.object(ghost.Bridge, 'start', capture))
    proc = None
    try:
        with store.session('Demo', monitor=monitor.argument, tcg=args.tcg) as (proc, log):
            try:
                assert len(captured) == 1
                with monitor.open() as qmp:
                    exercise(qmp, proc, log, *captured[0])
            finally:
                for src in (log, log.parent / 'qemu.log'):
                    if src.exists():
                        shutil.copyfile(src, work / src.name)
    finally:
        if proc is not None:
            monitor.cleanup(proc)
    captured[0][1].assert_not_called()
