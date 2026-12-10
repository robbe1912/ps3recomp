"""spurs_kick_all() of libs/spurs/cellSpurs.c kicks each live SPURS instance.

The fixture tests/spurs_kick.cpp runs the statements of the production file:
the instance table, spurs_kernel_notify, spurs_kick_mark, spurs_kick_wake,
spurs_kick_all and its status line. Each live instance gets one mark and one
wake, and the wake comes after the release of the instance lock. A kick during
a pass of another thread returns when the pass releases the lock. The fixture
runs with SPURS_KERNEL_NOTIFY off and on. Each source mutant must build and
must fail. No game input; no performance measurement.
"""
import datetime
import hashlib
import json
import os

from spurs_kick_fixture import ROOT, SOURCE, COMPAT, build, compilers, compat_object, line, run_mutants, statement, windows_branch

FIXTURE = ROOT / 'tests/spurs_kick.cpp'


MUTANTS = {
    'no-mark': ('kick = kick ? spurs_kick_mark(si) : 0;', 'kick = kick ? 1 : 0;'),
    'mark-off-dead-instance': (
        'int kick = si->ea == ea && si->kernel_live && !si->stopping && !si->starting;',
        'int kick = si->ea == ea;'),
    'wake-inside-lock': (
        'ReleaseSRWLockExclusive(&si->lock);\n        if (!kick) continue;',
        'if (!kick) { ReleaseSRWLockExclusive(&si->lock); continue; }'),
    'first-instance-only': ('if (!kick) continue;', 'if (!kick) continue;\n        break;'),
    'line-every-pass': (
        'if (kicks == shown || (shown && now_ms - last_line < SPURS_WAIT_KICK_LINE_MS)) return;',
        'if (kicks == shown) return;'),
    'no-kick-count': ('__atomic_fetch_add(&s_spurs_wait_kicks, 1, __ATOMIC_RELAXED);', ''),
}

STARTS = ('static int spurs_kernel_notify(void)', 'static int spurs_kick_mark(struct SpursInst* si)',
          'static void spurs_kick_wake(struct SpursInst* si)', 'void spurs_kick_all(void)',
          'static void spurs_wait_kick_report(unsigned long now_ms)')
LINES = ('#define MAX_SPURS_INST ', 'static uint64_t s_spurs_wait_kicks;', '#define SPURS_WAIT_KICK_LINE_MS ')

def extract(source):
    lines = [line(source, prefix) for prefix in LINES]
    lines += [statement(source, 'struct SpursPmSlot {'), statement(source, 'static struct SpursInst {')]
    lines += [statement(source, start) for start in STARTS]
    return windows_branch('\n'.join(lines) + '\n')

def main():
    cxx, cc = compilers()
    if not cxx or (os.name != 'nt' and not cc):
        if os.environ.get('CI'):
            raise SystemExit('FAIL: no C++ compiler' if not cxx else 'FAIL: no C compiler')
        print('SKIP: no C++ compiler' if not cxx else 'SKIP: no C compiler')
        return 0
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    out = ROOT / 'temp/checks' / ('spurs-kick-' + stamp)
    out.mkdir(parents=True)
    link = compat_object(out, cc)
    report = {'compiler': cxx, 'path': 'the #ifdef _WIN32 branches of the production file'}
    source = SOURCE.read_text(encoding='utf-8')
    text = extract(source)
    report['extract_sha256'] = hashlib.sha256(text.encode()).hexdigest()
    report['inputs'] = {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                        for path in (SOURCE, FIXTURE, COMPAT)}
    production_ok = True
    for mode in ('off', 'on'):
        passed, verdict, output = build(out, 'production-' + mode, text, 'SPURS_KICK_EXTRACT', FIXTURE,
                                        cxx, link, (mode,))
        report['production_' + mode] = dict(passed=passed, verdict=verdict, output=output)
        print(f'production {mode}:\n' + output)
        production_ok = production_ok and passed is True
    report['mutants'] = {}
    # A mutant that removes a kick is wrong only with SPURS_KERNEL_NOTIFY on.
    mutants_ok = run_mutants(out, report, text, 'SPURS_KICK_EXTRACT', FIXTURE, cxx, link, MUTANTS,
                             ('on',))
    ok = production_ok and mutants_ok
    (out / 'result.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    names = ', '.join(f'{name}={"killed" if all(m["killed"] for m in modes.values()) else "SURVIVED"}'
                      for name, modes in report['mutants'].items())
    print(f'{"PASS" if ok else "FAIL"}: production {"PASS" if production_ok else "FAIL"}; '
          f'mutants {len(report["mutants"])}: {names}', out)
    return 0 if ok else 1

if __name__ == '__main__':
    raise SystemExit(main())
