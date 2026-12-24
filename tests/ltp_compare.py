"""Compare two LTP result summaries of tests/test_x64_ltp.py (lock3b, wave 3b): every test that PASSed in BASE and does not
pass in NEW (and the reverse), per group.

    python -I tests/ltp_compare.py BASE_SUMMARY NEW_SUMMARY_OR_SERIAL_LOG
Lines "[64] LTP <group> <tag> <PASS|FAIL|BROK|CONF|WARN|TIMEOUT|NOTBUILT|SHELL> ..." are read from both files (a summary
or a raw serial log). Exit status 1 when a PASS became anything else."""
from pathlib import Path
import re
import sys

LINE = re.compile(r'\[64\] LTP (\S+) (\S+) (PASS|FAIL|BROK|CONF|WARN|TIMEOUT|NOTBUILT|SHELL)\b')


def load(path):
    results = {}
    for m in LINE.finditer(Path(path).read_text(errors='replace')):
        results[(m.group(1), m.group(2))] = m.group(3)
    return results


base, new = load(sys.argv[1]), load(sys.argv[2])
lost = sorted(k for k, v in base.items() if v == 'PASS' and new.get(k) not in (None, 'PASS'))
gained = sorted(k for k, v in new.items() if v == 'PASS' and base.get(k) not in (None, 'PASS'))
missing = sorted(k for k in base if k not in new)
count = lambda r, v: sum(1 for x in r.values() if x == v)
print(f'base: {len(base)} tests, {count(base, "PASS")} pass; new: {len(new)} tests, {count(new, "PASS")} pass')
print(f'PASS -> other: {len(lost)}'); [print('   ', g, t, base[(g, t)], '->', new[(g, t)]) for g, t in lost]
print(f'other -> PASS: {len(gained)}'); [print('   ', g, t, base.get((g, t)), '->', new[(g, t)]) for g, t in gained]
if missing: print(f'not run in new: {len(missing)} (e.g. {missing[:5]})')
sys.exit(1 if lost else 0)
