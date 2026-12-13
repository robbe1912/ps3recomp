#!/usr/bin/env python3
"""The SPURS snapshot scan makes the picks of the old scan.

The fixture includes the production cellSpurs.c. It compares three production
passes with a reference of the old scan: on a table of states, and on 100000
random states of 16 workloads and 6 lanes. It also checks SPURS_PICK_SNAPSHOT,
checks the line of SPURS_PICK_STATS, and times the old pass against the
snapshot pass. Each named mutant of the source must fail its intended assertion.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, default=root/'build/spurs-pick-snapshot-tests')
parser.add_argument('--compiler', default=os.environ.get('CC') or shutil.which('clang-cl' if os.name == 'nt' else 'cc'))
parser.add_argument('--time', action='store_true', help='also time the old pass against the snapshot pass')
args = parser.parse_args()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=True)
windows = os.name == 'nt'
FIXTURE = root/'tests/test_spurs_pick_snapshot.c'
UNITS = ['runtime/platform/win32_compat.c', 'runtime/memory/guest_read_sync.c', 'runtime/platform/thread_name.c']
INCLUDES = ['include', 'runtime/spu', 'runtime/platform']
exe = out/('fixture.exe' if windows else 'fixture')
env = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_', 'LBP_', 'GH3_'))}
env['SPURS_WAIT_PRIORITY'] = '1'   # the fixture counts the waits and the jobs


def command(fixture, binary, objects, extra=()):
    if windows:
        return ([args.compiler, '/nologo', '/std:c17', '/O2', '/UNDEBUG', '/Gy', '/Gw', '/W3', '/WX',
                 '/D_CRT_SECURE_NO_WARNINGS', '/DPS3_SPURS_SCHEDULER_OBSERVATION=0']
                + ['/I' + str(root/p) for p in INCLUDES] + list(extra)
                + ['/Fo' + str(objects) + os.sep, '/Fe' + str(binary)]
                + [str(fixture)] + [str(root/u) for u in UNITS] + ['/link', '/OPT:REF'])
    return ([args.compiler, '-std=gnu17', '-D_GNU_SOURCE', '-O2', '-UNDEBUG']
            + ['-I' + str(root/p) for p in INCLUDES] + list(extra)
            + [str(fixture)] + [str(root/u) for u in UNITS] + ['-pthread', '-o', str(binary)])


def build(directory, fixture, binary, extra=()):
    directory.mkdir(parents=True, exist_ok=True)
    cmd = command(fixture, binary, directory, extra)
    (directory/'command.json').write_text(json.dumps(cmd, indent=2))
    built = subprocess.run(cmd, cwd=directory, capture_output=True, text=True)
    (directory/'build.log').write_text(built.stdout + built.stderr)
    assert built.returncode == 0, 'The fixture must compile: ' + str(directory/'build.log')


def run(binary, switch, mode=None, **settings):
    """Run the fixture. switch is the value of SPURS_PICK_SNAPSHOT that the fixture must see."""
    r = subprocess.run([str(binary), str(switch)] + ([mode] if mode else []), cwd=binary.parent, env=dict(env, **settings),
                       capture_output=True, text=True, timeout=120)
    name = 'run' + ''.join('-' + k.removeprefix('SPURS_PICK_').lower() for k in settings) + ('-' + mode if mode else '')
    (binary.parent/(name + '.log')).write_text(r.stdout + r.stderr)
    return r


def equal_picks(r, switch):
    assert r.returncode == 0, 'The fixture failed; retain the run log\n' + r.stderr[-2000:]
    assert r.stdout.rstrip().endswith('PASS spurs pick snapshot: SPURS_PICK_SNAPSHOT switch ' + str(switch)), r.stdout[-500:]
    assert re.search(r'^PASS (\d+) rows of the state table: 16 workloads, 6 lanes$', r.stdout, re.M), r.stdout
    assert 'PASS 100000 random states' in r.stdout, r.stdout


build(out, FIXTURE, exe)
for settings, switch in [({}, 1), ({'SPURS_PICK_SNAPSHOT': '1'}, 1), ({'SPURS_PICK_SNAPSHOT': '0'}, 0)]:
    r = run(exe, switch, **settings)
    equal_picks(r, switch)
    assert '[SPURS_PICK]' not in r.stderr, 'SPURS_PICK_STATS is off'
    rows = re.search(r'^PASS (\d+) rows of the state table', r.stdout, re.M)[1]
    print('PASS equal picks of the old scan, the snapshot pass and one snapshot by lane: '
          + str(int(rows)) + ' table rows and 100000 random states, SPURS_PICK_SNAPSHOT='
          + (list(settings.values()) or ['unset'])[0])

r = run(exe, 1, 'stats', SPURS_PICK_STATS='1')
assert r.returncode == 0, 'The stats run failed; retain run-stats.log\n' + r.stderr[-2000:]
lines = re.findall(r'^\[SPURS_PICK\] (.*)$', r.stderr, re.M)
assert len(lines) == 1 and re.fullmatch(r'passes=512 snapshot_us=\d+ scan_us=\d+ picks=0 none=3072', lines[0]), r.stderr
print('PASS SPURS_PICK_STATS=1 prints one line for 512 passes: ' + lines[0])

times = []
if args.time:
    r = run(exe, 1, 'time')
    assert r.returncode == 0, 'The time run failed; retain run-time.log\n' + r.stderr[-2000:]
    times = re.findall(r'^TIME (\S+) old_us=(\d+\.\d+) snapshot_us=(\d+\.\d+)$', r.stdout, re.M)
    assert len(times) == 3, r.stdout
    for what, old, snapshot in times:
        print('TIME %-20s old pass %6s us   snapshot pass %6s us   median by pass' % (what, old, snapshot))

# Each mutant is (name, before, after, SPURS_PICK_STATS, mode, text of the failure).
production = (root/'libs/spurs/cellSpurs.c').read_text()
MUTANTS = [
    ('snapshot-signal-not-cleared',
     '        s->signal &= ~(0x8000u >> wid);\n', '', None, None, 'FAIL signal-one-lane'),
    ('snapshot-order-wanted-last',
     '        int at = spurs_wait_priority_at(wanted, &cursor, checked);\n',
     '        int at = spurs_wait_priority_at(-1, &cursor, checked);\n', None, None, 'FAIL wanted-first'),
    ('snapshot-ignores-lane-priority',
     '        if (!(s->lanes[wid] & (1u << sn)))\n            continue; /* priority zero makes this physical lane ineligible */\n',
     '', None, None, 'FAIL priority-zero-lanes'),
    ('snapshot-ignores-contention',
     '        u32 maxcont = s->maxcont[wid];\n        if (!maxcont || si->active[wid] >= maxcont) continue;\n',
     '        u32 maxcont = s->maxcont[wid];\n        if (!maxcont) continue;\n', None, None, 'FAIL kick-one-lane'),
    ('snapshot-unkicked-admitted',
     '        if (spurs_pick_deferred(si, wid, kicked, mode)) continue;\n        si->active[wid]++;\n        s->signal',
     '        if (spurs_pick_deferred(si, wid, 1, mode)) continue;\n        si->active[wid]++;\n        s->signal',
     None, None, 'FAIL kick-nothing'),
    ('snapshot-backoff-kept',
     "        int kicked = s->ready[wid] || (s->signal & (0x8000u >> wid));\n        if (kicked) si->idle[wid] = 0;\n",
     "        int kicked = s->ready[wid] || (s->signal & (0x8000u >> wid));\n", None, None, 'FAIL self-signal-then-idle'),
    ('snapshot-cursor-not-stored',
     '    si->cursor = cursor;\n    if (s->t1) {\n', '    if (s->t1) {\n', None, None, 'FAIL kick-one-lane'),
    ('snapshot-workload-of-other-instance',
     "        if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != ea) continue;\n        s->listed[wid] = 1;\n",
     "        if (!s_workloads[wid].in_use) continue;\n        s->listed[wid] = 1;\n", None, None,
     'FAIL kick-round-robin'),
    ('snapshot-policy-not-lifted',
     '        if (!s->fn[wid]) continue;\n', '', None, None, 'FAIL not-lifted'),
    ('wanted-cache-stale',
     '    if (si && si->wanted_epoch == epoch && si->wanted_list == list)\n',
     '    if (si && si->wanted_list == list)\n', None, None, 'FAIL random state'),
    ('switch-zero-ignored',
     '        r = !(e && e[0] == \'0\' && e[1] == \'\\0\');\n', '        (void)e; r = 1;\n', None, None,
     'spurs_pick_snapshot_on() == expected'),
    ('stats-line-missing',
     '    if (s->t1) spurs_pick_report();\n', '    if (s->t1 && s->pick[0] < -1) spurs_pick_report();\n', '1', 'stats',
     's_pick_none == 0'),
]
rejected = []
for name, before, after, stats, mode, failure in MUTANTS:
    assert production.count(before) == 1, 'The text of the mutant must occur once: ' + name
    directory = out/name
    (directory/'tests').mkdir(parents=True, exist_ok=True)
    (directory/'libs/spurs').mkdir(parents=True, exist_ok=True)
    shutil.copy2(FIXTURE, directory/'tests'/FIXTURE.name)
    (directory/'libs/spurs/cellSpurs.c').write_text(production.replace(before, after))
    binary = directory/exe.name
    flag = '/I' if windows else '-I'
    build(directory, directory/'tests'/FIXTURE.name, binary, [flag + str(root/p) for p in ('tests', 'libs/spurs')])
    settings = {'SPURS_PICK_STATS': stats} if stats else {}
    if name == 'switch-zero-ignored':
        settings['SPURS_PICK_SNAPSHOT'] = '0'
    r = run(binary, 0 if name == 'switch-zero-ignored' else 1, mode, **settings)
    assert r.returncode != 0 and failure in r.stdout + r.stderr, 'Mutant escaped or failed for another reason: ' + name + '\n' + \
        (r.stdout + r.stderr)[-2000:]
    rejected.append(name)
    print('PASS ' + name + ' mutant rejected: ' + failure)
paths = ['libs/spurs/cellSpurs.c', 'tests/test_spurs_pick_snapshot.c', 'tools/test_spurs_pick_snapshot.py']
(out/'result.json').write_text(json.dumps({'compiler': args.compiler, 'mutants_rejected': rejected,
                                           'time_us': {what: {'old': float(old), 'snapshot': float(snapshot)} for what, old, snapshot in times},
                                           'sources': {p: hashlib.sha256((root/p).read_bytes()).hexdigest() for p in paths}}, indent=2))
print('PASS spurs pick snapshot on ' + os.name + '; ' + str(len(rejected)) + ' mutants rejected')
