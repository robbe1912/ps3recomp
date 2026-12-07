#!/usr/bin/env python3
"""SPURS lane hold (SPURS_LANE_HOLD): a free lane stays free for the workload
that a PPU thread waits on. Runs the real scheduler with manufactured policy
modules, and rejects source and header mutants."""
import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutants', action='store_true', help='Reject source and header mutants')
parser.add_argument('--syntax', action='store_true', help='Check the standalone production translation unit')
parser.add_argument('--base', type=Path,
                    help='Base cellSpurs.c. Its object must equal the object of this tree with the rule compiled out')
parser.add_argument('--output', type=Path, default=root/'build/spurs-lane-hold-tests')
parser.add_argument('--compiler', default=os.environ.get('CC') or
                    shutil.which('clang-cl' if os.name == 'nt' else 'cc'))
args = parser.parse_args()
if not args.compiler:
    print('SKIP SPURS lane hold: no C17 compiler. Set CC or --compiler.')
    sys.exit(0)
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=True)
nt = os.name == 'nt'
units = ['spu_channels','spu_drain','spu_lockstep','spu_coherency','spu_workload',
         'spurs_policy','spurs_job','spu_tsp_weak','spu_vm_pagemap',
         'spurs_policy_blob_weak','spu_interp','spu_float_simd','spu_task_lifecycle']
sources = [root/'tests/test_spurs_lane_hold.c',
           *[root/'runtime/spu'/f'{unit}.c' for unit in units],
           root/'runtime/platform/win32_compat.c',
           root/'runtime/memory/guest_read_sync.c',
           root/'runtime/platform/thread_name.c',
           root/'runtime/diag/spurs_scheduler_observer.c']
objects = [out/'obj'/(path.stem+('.obj' if nt else '.o')) for path in sources]
exe = out/('fixture.exe' if nt else 'fixture')
includes = [root/'include', root/'runtime/spu', root/'runtime/platform']
env = {key: value for key, value in os.environ.items()
       if not key.startswith(('SPU_','SPURS_','YDKJ_','LBP_','GH3_'))}


def options(defines=(), extra=()):
    if nt:
        return ['/nologo','/std:c17','/O2','/UNDEBUG','/Gy','/Gw',*defines,
                *['/I'+str(path) for path in (*includes,*extra)]]
    return ['-std=gnu17','-D_GNU_SOURCE','-O1','-UNDEBUG','-ffunction-sections','-fdata-sections',
            *defines,*['-I'+str(path) for path in (*includes,*extra)]]


def execute(command, log, timeout=900):
    log.with_suffix('.command.json').write_text(json.dumps(command, indent=2))
    ran = subprocess.run(command, env=env, cwd=out, capture_output=True, text=True, timeout=timeout)
    log.write_text(ran.stdout+ran.stderr)
    assert ran.returncode == 0, 'Command failed; retain '+str(log)+'\n'+(ran.stdout+ran.stderr)[-2000:]


def compile(source, obj, log, defines=(), extra=()):
    obj.parent.mkdir(parents=True, exist_ok=True)
    execute([args.compiler, *options(defines, extra), '/c' if nt else '-c', str(source),
             ('/Fo' if nt else '-o')+str(obj)], log)


def link(members, binary, log):
    if nt:
        execute([args.compiler, *map(str, members), '/Fe'+str(binary), '/link', '/OPT:REF'], log)
    else:
        execute([args.compiler, *map(str, members), '-pthread', '-lm',
                 '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections',
                 '-o', str(binary)], log)


for source, obj in zip(sources, objects):
    compile(source, obj, out/(obj.stem+'.build.log'))
link(objects, exe, out/'link.log')

runs = 0


def run(case, mode, values, binary=exe):
    """One process of the fixture: `case` with the rule expected on (mode 1) or off (mode 0)."""
    global runs
    runs += 1
    ran = subprocess.run([str(binary), case, str(mode)], env=dict(env, **values), cwd=binary.parent,
                         capture_output=True, text=True, timeout=120)
    (binary.parent/f'run-{runs:03d}-{case}-{mode}.log').write_text(ran.stdout+ran.stderr)
    return ran


def passed(ran, case, mode, line):
    """The case passed, and the report line is present only with SPURS_LANE_HOLD=1."""
    return (ran.returncode == 0 and f'PASS SPURS lane hold {case} hold={mode}' in ran.stdout
            and ('[SPURS_LANE_HOLD] holds=' in ran.stderr) == line)


def expect(ran, case, mode, line, values):
    assert passed(ran, case, mode, line), (
        f'{case} hold={mode} {values} failed; retain the run log\n'+(ran.stdout+ran.stderr)[-2500:])


ON = {'SPURS_WAIT_PRIORITY': '1', 'SPURS_LANE_HOLD': '1'}
WAIT = {'SPURS_WAIT_PRIORITY': '1'}
ALONE = {'SPURS_LANE_HOLD': '1'}
CASES = ['nowait','free','busy','cleared','one','priority','beside']
# Every case with the rule on and with the rule off, once per coordinator mode.
for notify, label in (({}, 'poll coordinator'), ({'SPURS_KERNEL_NOTIFY': '1'}, 'publication coordinator')):
    for case in CASES:
        expect(run(case, 1, dict(ON, **notify)), case, 1, True, dict(ON, **notify))
        expect(run(case, 0, dict(WAIT, **notify)), case, 0, False, dict(WAIT, **notify))
    print(f'PASS SPURS lane hold: {len(CASES)} cases with the rule on and off, {label}')
# Only the exact value 1 turns the rule on.
for value in ['', '0', 'true', '11', '1 ', ' 1', '01', 'on']:
    values = dict(WAIT, SPURS_LANE_HOLD=value)
    expect(run('free', 0, values), 'free', 0, False, values)
print('PASS SPURS lane hold: 8 values other than 1 keep the rule off')
# The switch alone holds nothing: the rule needs SPURS_WAIT_PRIORITY=1.
expect(run('nowait', 0, ALONE), 'nowait', 0, True, ALONE)
expect(run('alone', 0, ALONE), 'alone', 0, True, ALONE)
print('PASS SPURS lane hold: without SPURS_WAIT_PRIORITY the switch holds no lane')

HEADER, SOURCE = 'libs/spurs/spurs_lane_hold.h', 'libs/spurs/cellSpurs.c'
SWITCH = "v = e && e[0] == '1' && !e[1];"
HOLD_GUARD = "    if (!spurs_lane_hold_on() || wanted < 0 || !wanted_here || si->nspus < 2) return 0;\n"
HOLD_CHECK = "        if ((int)wid != wanted && spurs_lane_hold(si, wanted, wanted_here)) {\n"
ELIGIBLE = "        if ((int)wid == wanted) wanted_here = 1;   /* each check but the one for demand passed */\n"
WANTED = ("        const int wanted = spurs_wait_priority_workload(spurs_wait_priority_job_list(),\n"
          "                                                        spurs_wait_priority_data, (void *)(uintptr_t)ea);\n")
LATCHED = ("        const int wanted_now = spurs_wait_priority_workload(spurs_wait_priority_job_list(),\n"
           "                                                        spurs_wait_priority_data, (void *)(uintptr_t)ea);\n"
           "        static int s_last_wanted = -1;   /* mutant: the workload of the last wait stays wanted */\n"
           "        if (wanted_now >= 0) s_last_wanted = wanted_now;\n"
           "        const int wanted = s_last_wanted;\n")
REPORT_LINE = '[SPURS_LANE_HOLD] holds='
def header(old, new=''):
    return [(HEADER, old, new)]


def source(old, new=''):
    return [(SOURCE, old, new)]


WORKER_WANTED = ("                const int wanted = spurs_wait_priority_workload(\n"
                 "                    spurs_wait_priority_job_list(),\n"
                 "                    spurs_wait_priority_data, (void *)(uintptr_t)si->ea);\n")
WORKER_LATCHED = ("                const int wanted_now = spurs_wait_priority_workload(\n"
                  "                    spurs_wait_priority_job_list(),\n"
                  "                    spurs_wait_priority_data, (void *)(uintptr_t)si->ea);\n"
                  "                static int s_last_wanted = -1;   /* mutant */\n"
                  "                if (wanted_now >= 0) s_last_wanted = wanted_now;\n"
                  "                const int wanted = s_last_wanted;\n")
NO_HOLD = 'the held lane ran a poll of the other workload'
# name, edits, case, mode, environment, text of the failure
MUTANTS = [
    ('switch-any-value', header(SWITCH, "v = e && e[0];"), 'free', 0,
     dict(WAIT, SPURS_LANE_HOLD='0'), 'the free lane did not take other work'),
    ('switch-prefix', header(SWITCH, "v = e && e[0] == '1';"), 'free', 0,
     dict(WAIT, SPURS_LANE_HOLD='11'), 'the free lane did not take other work'),
    ('switch-always-off', header(SWITCH, "v = 0;"), 'free', 1, ON, NO_HOLD),
    ('lane-without-priority-held', header(" || !wanted_here"), 'priority', 1, ON,
     'did not take other work'),
    ('waited-lanes-counted', header("others += si->slots[sn].busy && (int)si->slots[sn].wid != wanted;",
                                    "others += si->slots[sn].busy;"), 'beside', 1, ON,
     'did not take other work beside'),
    ('limit-too-large', header("return others >= si->nspus - 1;", "return others >= si->nspus;"),
     'free', 1, ON, NO_HOLD),
    ('one-lane-held', header(" || si->nspus < 2"), 'one', 1, ON, 'the only lane did not take other work'),
    ('hold-without-wait', header(HOLD_GUARD, "    if (!spurs_lane_hold_on() || si->nspus < 2) return 0;\n"),
     'nowait', 1, ON, 'without a wait all six lanes take other work'),
    ('holds-not-counted', header("    s_lane_hold_holds++;\n"), 'free', 1, ON,
     'the free lane was not held'),
    ('blocks-not-counted', header("    s_lane_hold_blocked++;\n"), 'free', 1, ON,
     'no admission of other work was refused'),
    ('report-without-switch', header(
        "    if (!spurs_lane_hold_on() || now_ms - s_lane_hold_last_line < SPURS_LANE_HOLD_LINE_MS)\n",
        "    if (now_ms - s_lane_hold_last_line < SPURS_LANE_HOLD_LINE_MS)\n"),
     'nowait', 0, WAIT, REPORT_LINE),
    ('hold-check-lost', source(HOLD_CHECK,
        "        if ((int)wid != wanted && 0 && spurs_lane_hold(si, wanted, wanted_here)) {\n"),
     'free', 1, ON, NO_HOLD),
    ('waited-workload-held', source(HOLD_CHECK,
        "        if (spurs_lane_hold(si, wanted, wanted_here)) {\n"),
     'free', 1, ON, 'the waited workload did not start'),
    ('eligibility-lost', source(ELIGIBLE), 'free', 1, ON, NO_HOLD),
    ('hold-stays-after-clear', source(WANTED, LATCHED)+source(WORKER_WANTED, WORKER_LATCHED),
     'cleared', 1, ON, 'after the wait a free lane did not take other work'),
]


def variant(name, edits):
    """A copy of the fixture inputs with the edits applied, compiled and linked."""
    directory = out/name
    shutil.copytree(root/'libs/spurs', directory/'libs/spurs', dirs_exist_ok=True)
    (directory/'tests').mkdir(parents=True, exist_ok=True)
    shutil.copy2(root/'tests/test_spurs_lane_hold.c', directory/'tests/test_spurs_lane_hold.c')
    for relative, old, new in edits:
        path = directory/relative
        text = path.read_text()
        assert text.count(old) == 1, f'{name}: the anchor must occur once in {relative}'
        path.write_text(text.replace(old, new))
    obj = directory/('fixture.obj' if nt else 'fixture.o')
    compile(directory/'tests/test_spurs_lane_hold.c', obj, directory/'build.log',
            extra=(root/'tests', root/'libs/spurs'))
    binary = directory/('fixture.exe' if nt else 'fixture')
    link([obj, *objects[1:]], binary, directory/'link.log')
    return binary


compiled_out = ('/DPS3_SPURS_LANE_HOLD=0',) if nt else ('-DPS3_SPURS_LANE_HOLD=0',)
if args.mutants:
    for name, edits, case, mode, values, failure in MUTANTS:
        binary = variant(name, edits)
        ran = run(case, mode, values, binary)
        text = ran.stdout+ran.stderr
        if failure == REPORT_LINE:
            rejected = failure in ran.stderr    # the line must not come with the switch off
        else:
            rejected = ran.returncode != 0 and failure in text
        assert rejected, f'mutant {name} was not rejected by {case} hold={mode}\n'+text[-1500:]
        print(f'PASS SPURS lane hold mutant rejected: {name} ({case} hold={mode})')
    print(f'PASS SPURS lane hold: {len(MUTANTS)} mutants rejected')

if args.syntax:
    for defines in ((), compiled_out):
        command = [args.compiler, *options(defines), '/Zs' if nt else '-fsyntax-only',
                   str(root/'libs/spurs/cellSpurs.c')]
        log = out/('production-syntax.log' if not defines else 'production-compiled-out-syntax.log')
        log.with_suffix('.command.json').write_text(json.dumps(command, indent=2))
        ran = subprocess.run(command, env=env, cwd=out, capture_output=True, text=True, timeout=300)
        log.write_text(ran.stdout+ran.stderr)
        assert ran.returncode == 0, 'Production syntax failed: '+str(log)+'\n'+(ran.stdout+ran.stderr)[-2000:]
    print('PASS SPURS lane hold: cellSpurs.c compiles alone with the rule compiled in and compiled out')

if args.base:
    # The default build must not change the translation unit: compiled out, it
    # must give the object of the base revision. NDEBUG removes __FILE__ from
    # the objects, so the two paths of the sources do not matter.
    directory = out/'base'
    shutil.copytree(root/'libs/spurs', directory/'libs/spurs', dirs_exist_ok=True)
    shutil.copy2(args.base, directory/'libs/spurs/cellSpurs.c')
    quiet = ('/DNDEBUG',) if nt else ('-DNDEBUG',)
    base_obj = directory/('base.obj' if nt else 'base.o')
    tree_obj = out/('compiled-out.obj' if nt else 'compiled-out.o')
    compile(directory/'libs/spurs/cellSpurs.c', base_obj, directory/'build.log', quiet,
            extra=(root/'tests', root/'libs/spurs'))
    compile(root/'libs/spurs/cellSpurs.c', tree_obj, out/'compiled-out.build.log',
            (*quiet, *compiled_out))
    # A COFF object starts with the time of its compile: bytes 4 to 7 differ.
    if nt:
        for obj in (base_obj, tree_obj):
            data = obj.read_bytes()
            obj.write_bytes(data[:4] + b'\0\0\0\0' + data[8:])
    assert base_obj.read_bytes() == tree_obj.read_bytes(), (
        'cellSpurs.c with the rule compiled out differs from the base object: '
        f'{hashlib.sha256(base_obj.read_bytes()).hexdigest()} against {hashlib.sha256(tree_obj.read_bytes()).hexdigest()}')
    print('PASS SPURS lane hold: cellSpurs.c with the rule compiled out equals the base object '
          f'({hashlib.sha256(tree_obj.read_bytes()).hexdigest()[:16]})')
print(f'PASS SPURS lane hold on {platform.system()}; {runs} fixture runs, no title inputs or skipped execution')
