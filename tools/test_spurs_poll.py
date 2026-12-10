"""The period parser of libs/spurs/cellSpurs.c (SPURS_KERNEL_POLL_US).

The fixture tests/spurs_poll.cpp runs the statements of the production file:
the two limits and spurs_kernel_poll_us. The parser reads the variable one
time for each process, so each value is one run of the fixture. 50, 1000 and
10000 set the period. 0, -1 and abc keep the default and print one line. An
empty value and no value keep the default and print no line. Each source
mutant must build and must fail. No game input; no performance measurement.
"""
import datetime
import hashlib
import json
import os
import subprocess

from spurs_kick_fixture import ROOT, SOURCE, COMPAT, build, compilers, compat_object, line, statement

FIXTURE = ROOT / 'tests/spurs_poll.cpp'

# value of SPURS_KERNEL_POLL_US, period, number of lines on stderr
VALUES = [('50', 50, 0), ('1000', 1000, 0), ('10000', 10000, 0), ('0', 1000, 1), ('-1', 1000, 1),
          ('abc', 1000, 1), ('', 1000, 0), ('-', 1000, 0), ('50abc', 1000, 1), (' 50', 50, 0)]

MUTANTS = {
    'no-minimum': ('n >= SPURS_KERNEL_POLL_US_MIN && n <= SPURS_KERNEL_POLL_US_MAX',
                   'n <= SPURS_KERNEL_POLL_US_MAX'),
    'no-maximum': ('n >= SPURS_KERNEL_POLL_US_MIN && n <= SPURS_KERNEL_POLL_US_MAX',
                   'n >= SPURS_KERNEL_POLL_US_MIN'),
    'digits-prefix': ('end && !*end && ', ''),
    'other-default': ('period = (u64)SPURS_KERNEL_POLL_MS * 1000;', 'period = 500;'),
    'no-line': (
        '            fprintf(stderr, "[SPURS_KERNEL_POLL] SPURS_KERNEL_POLL_US=%s is not %d to %d; '
        'the period stays %llu us\\n",\n'
        '                    e, SPURS_KERNEL_POLL_US_MIN, SPURS_KERNEL_POLL_US_MAX, '
        '(unsigned long long)period);\n', '            ;\n'),
}


def extract(source):
    text = [line(source, '#define SPURS_KERNEL_POLL_US_MIN '), line(source, '#define SPURS_KERNEL_POLL_US_MAX '),
            statement(source, 'static u64 spurs_kernel_poll_us(void)')]
    return '\n'.join(text) + '\n'


def run(exe, value, period, lines):
    """Returns (passed, verdict, output) of one value."""
    folder = exe.parent / ('run-' + (value or 'empty'))
    folder.mkdir()
    try:
        ran = subprocess.run([str(exe), value], cwd=folder, capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return False, 'TIMEOUT after 120 s', ''
    printed = len(ran.stderr.strip().splitlines())
    want = f'[poll] period={period}'
    got = ran.stdout.strip().splitlines()
    passed = ran.returncode == 0 and got == [want] and printed == lines
    return passed, f'{value!r} rc={ran.returncode} stdout={ran.stdout.strip()!r} stderr_lines={printed}', \
        ran.stdout + ran.stderr


def one_build(out, label, text, cxx, link):
    """Builds the fixture with text, then runs each value."""
    first = VALUES[0]
    passed, verdict, output = build(out, label, text, 'SPURS_POLL_EXTRACT', FIXTURE, cxx, link, (first[0],))
    if passed is None:
        return None, False, verdict, output
    exe = out / label / ('fixture.exe' if os.name == 'nt' else 'fixture')
    ok, outputs = True, []
    for value, period, lines in VALUES:
        good, verdict, output = run(exe, value, period, lines)
        ok = ok and good
        outputs.append(('PASS ' if good else 'FAIL ') + verdict)
    return True, ok, '\n'.join(outputs), '\n'.join(outputs)


def main():
    cxx, cc = compilers()
    if not cxx or (os.name != 'nt' and not cc):
        if os.environ.get('CI'):
            raise SystemExit('FAIL: no C++ compiler' if not cxx else 'FAIL: no C compiler')
        print('SKIP: no C++ compiler' if not cxx else 'SKIP: no C compiler')
        return 0
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    out = ROOT / 'temp/checks' / ('spurs-poll-' + stamp)
    out.mkdir(parents=True)
    link = compat_object(out, cc)
    source = SOURCE.read_text(encoding='utf-8')
    text = extract(source)
    report = {'compiler': cxx, 'extract_sha256': hashlib.sha256(text.encode()).hexdigest(),
              'inputs': {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                         for path in (SOURCE, FIXTURE, COMPAT)}}
    built, production_ok, verdict, output = one_build(out, 'production', text, cxx, link)
    report['production'] = dict(built=built, passed=production_ok, verdict=verdict, output=output)
    print('production:\n' + output)
    report['mutants'] = {}
    mutants_ok = built and production_ok
    for name, (old, new) in MUTANTS.items():
        if text.count(old) != 1:
            raise SystemExit(f'Mutant {name}: expected one occurrence of its original text, found {text.count(old)}')
        built, passed, verdict, output = one_build(out, 'mutant-' + name, text.replace(old, new), cxx, link)
        report['mutants'][name] = dict(built=built, passed=passed, verdict=verdict, output=output)
        print(f'mutant {name}: ' + ('BUILD FAILED' if built is None else 'SURVIVED' if passed else 'killed'))
        mutants_ok = mutants_ok and built and not passed
    (out / 'result.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    print(f'{"PASS" if mutants_ok else "FAIL"}: period parser, production '
          f'{"PASS" if production_ok else "FAIL"}, {len(report["mutants"])} mutants', out)
    return 0 if mutants_ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
