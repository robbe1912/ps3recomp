#!/usr/bin/env python3
"""A contended sys_lwmutex_trylock answers CELL_EBUSY (0x8001000A).

lv2 answers a trylock on an lwmutex that another thread holds with CELL_EBUSY.
The handler answered 0x8001000B (CELL_ETIMEDOUT). Only sys_lwmutex_lock
returns that code, when its timeout expires. A title that polls with trylock
and blocks only on EBUSY takes any other code as success and enters without
the lock (robbe1912/motorstorm-mv-recomp#402).

Compiles the production sys_lwmutex_trylock of runtime/ppu/ppu_sysprx.cpp with
runtime/ppu/tests/lwmutex_trylock_busy.cpp over stub guest memory: no guest
thread, two guest contexts on one host thread meet on one lwmutex.

The production file has two paths for the handler: the state word under
#ifdef _WIN32 and the semaphore under #else. Every host runs the state word
path (on POSIX through runtime/platform/win32_compat). Linux and macOS also
run the semaphore path, the one their production code takes. Each path must
pass, and its four source mutants must fail.

No game input; no performance claim.
"""
import datetime
import hashlib
import json
import os

from lwmutex_fixture import ROOT, SOURCE, COMPAT, build, branch, compilers, compat_object

FIXTURE = ROOT / 'runtime/ppu/tests/lwmutex_trylock_busy.cpp'
STARTS = ('static long lwm_try_take(struct LwmSlot* sl)', 'static void sys_lwmutex_trylock(ppu_context* ctx)')
DEFINES = ('LWM_OWNER', 'LWM_RECUR', 'LWM_SELF', 'LWM_FREE', 'LWM_HELD')
BUSY = 'ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001000Au; return; }'
RECURSIVE = 'if (vm_read32(lwm + LWM_OWNER) == self && vm_read32(lwm + LWM_RECUR) > 0) {'
MUTANTS = {  # name: (original, replacement)
    'timeout-code': (BUSY, BUSY.replace('0x8001000Au', '0x8001000Bu')),
    'caller-owns-when-held': (BUSY, BUSY.replace('return; }', '}')),
    'ok-when-held': (BUSY, BUSY.replace('ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001000Au;', 'ctx->gpr[3] = 0;')),
    'same-thread-is-contended': (RECURSIVE, 'if (0) {'),
}
PATHS = (('state word', True), ('semaphore', False))   # the second path only where the host runs it


def extract(source):
    lines = []
    for name in DEFINES:
        found = [line for line in source.splitlines()
                 if line.startswith(f'#define {name} ') or line.startswith(f'#define {name}(')]
        if len(found) != 1:
            raise SystemExit(f'Expected one define of {name} in {SOURCE}')
        lines.append(found[0])
    for start in STARTS:
        if source.count(start) != 1:
            raise SystemExit(f'Expected one occurrence of {start!r} in {SOURCE}')
        begin = source.index(start)
        if begin and source[begin - 1] != '\n':
            raise SystemExit(f'{start} must start on its own line')
        open_brace = source.index('{', begin)
        depth = 0
        end = None
        for index in range(open_brace, len(source)):
            if source[index] == '{':
                depth += 1
            elif source[index] == '}':
                depth -= 1
                if depth == 0:
                    end = index + 1
                    break
        if end is None:
            raise SystemExit(f'No closing brace for {start}')
        body = source[begin:end]
        if not body.startswith(start + '\n{'):
            raise SystemExit(f'{start} must start on its own line')
        lines.append(body)
    return '\n'.join(lines) + '\n'


def failed(output):
    """The assertion lines of the fixture that failed, in order."""
    return [line for line in output.splitlines() if line.endswith(': FAILED')]


def main():
    cxx, cc = compilers()
    if not cxx or (os.name != 'nt' and not cc):
        if os.environ.get('CI'):
            raise SystemExit('FAIL: no C++ compiler' if not cxx else 'FAIL: no C compiler')
        print('SKIP: no C++ compiler' if not cxx else 'SKIP: no C compiler')
        return 0
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    out = ROOT / 'temp/checks' / ('lwmutex-trylock-busy-' + stamp)
    out.mkdir(parents=True)
    link = compat_object(out, cc)
    source = SOURCE.read_text(encoding='utf-8')
    report = {}
    report['compiler'] = cxx
    report['inputs'] = {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                        for path in (SOURCE, FIXTURE, COMPAT)}
    ok = True
    raw = extract(source)
    for path_name, windows in PATHS:
        if not windows and os.name == 'nt':
            continue   # Windows never takes the semaphore path
        text = branch(raw, windows)
        if windows:   # the fixture checks the state word only where it is the lock
            text = '#define LWM_STATE_PATH 1\n' + text
        label = 'production' if windows else 'production-semaphore'
        passed, verdict, output = build(out, label, text, 'TRYLOCK_EXTRACT', FIXTURE, cxx, link)
        result = dict(passed=passed, verdict=verdict, output=output)
        print(f'{path_name} path production:\n' + output)
        path_ok = passed is True
        mutants = {}
        for name, (old, new) in MUTANTS.items():
            if text.count(old) != 1:
                raise SystemExit(f'Mutant {name} of the {path_name} path: expected one occurrence of its original text, found {text.count(old)}')
            label = ('mutant-' if windows else 'mutant-semaphore-') + name
            passed, verdict, output = build(out, label, text.replace(old, new), 'TRYLOCK_EXTRACT', FIXTURE, cxx, link)
            if passed is None:   # a mutant that does not build proves nothing
                mutants[name] = dict(built=False, killed=False, output=output)
                print(f'mutant {name}: BUILD FAILED\n' + output)
                continue
            killed = passed is False
            mutants[name] = dict(built=True, killed=killed, verdict=verdict, output=output)
            print(f'mutant {name}: ' + ('killed: ' + ' | '.join(failed(output)[:2] or [verdict]) if killed else 'SURVIVED'))
        mutants_ok = all(m['built'] and m['killed'] for m in mutants.values())
        report[path_name] = dict(extract_sha256=hashlib.sha256(text.encode()).hexdigest(), production=result, mutants=mutants)
        print(f'{"PASS" if path_ok and mutants_ok else "FAIL"}: {path_name} path production '
              f'{"PASS" if path_ok else "FAIL"}; mutants {len(mutants)}: ' + ', '.join(
                  f'{name}={"BUILD FAILED" if not m["built"] else "killed" if m["killed"] else "SURVIVED"}'
                  for name, m in mutants.items()))
        ok &= path_ok and mutants_ok
    (out / 'result.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    print('PASS' if ok else 'FAIL', out)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
