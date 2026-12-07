#!/usr/bin/env python3
"""A contended sys_lwmutex_trylock answers CELL_EBUSY (0x8001000A).

lv2 answers a trylock on an lwmutex that another thread holds with CELL_EBUSY.
The handler answered 0x8001000B (CELL_ETIMEDOUT). Only sys_lwmutex_lock
returns that code, when its timeout expires. A title that polls with trylock
and blocks only on EBUSY takes any other code as success and enters without
the lock (robbe1912/motorstorm-mv-recomp#402).

Compiles the production sys_lwmutex_trylock of runtime/ppu/ppu_sysprx.cpp with
runtime/ppu/tests/lwmutex_trylock_busy.cpp: stub guest memory and one
semaphore, as the handler uses. Two guest contexts on one host thread meet on
one lwmutex. Four source mutants must fail. On POSIX hosts the semaphore and
the wait come from runtime/platform/win32_compat.

No game input; no performance claim.
"""
import datetime
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'runtime/ppu/ppu_sysprx.cpp'
FIXTURE = ROOT / 'runtime/ppu/tests/lwmutex_trylock_busy.cpp'
COMPAT = ROOT / 'runtime/platform/win32_compat.c'
START = 'static void sys_lwmutex_trylock(ppu_context* ctx)'
DEFINES = ('LWM_OWNER', 'LWM_RECUR', 'LWM_SELF')
BUSY = 'ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001000Au; return; }'
MUTANTS = {  # name: (original, replacement)
    'timeout-code': (BUSY, BUSY.replace('0x8001000Au', '0x8001000Bu')),
    'caller-owns-when-held': (BUSY, BUSY.replace('return; }', '}')),
    'ok-when-held': (BUSY, BUSY.replace('ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001000Au;', 'ctx->gpr[3] = 0;')),
    'same-thread-is-contended': ('if (vm_read32(lwm + LWM_OWNER) == self && vm_read32(lwm + LWM_RECUR) > 0) {',
                                 'if (0) {'),
}


def extract(source):
    lines = []
    for name in DEFINES:
        found = [line for line in source.splitlines()
                 if line.startswith(f'#define {name} ') or line.startswith(f'#define {name}(')]
        if len(found) != 1:
            raise SystemExit(f'Expected one define of {name} in {SOURCE}')
        lines.append(found[0])
    begin = source.find(START)
    if begin < 0:
        raise SystemExit(f'{START} not found in {SOURCE}')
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
        raise SystemExit(f'No closing brace for {START}')
    body = source[begin:end]
    if not body.startswith(START + '\n{'):
        raise SystemExit(f'{START} must start on its own line')
    lines.append(body)
    return '\n'.join(lines) + '\n'


def compilers():
    """The C++ compiler of this host and, on POSIX, the C compiler of the
    compatibility layer. None where the host has none."""
    if os.name == 'nt':
        return os.environ.get('MV_CLANG') or shutil.which('clang-cl'), None
    cxx = os.environ.get('CXX') or shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')
    return cxx, os.environ.get('CC') or shutil.which('cc')


def command(cxx, cxxflags, define, inc, exe, folder, link):
    """The compile and link command of one fixture build on this host."""
    define = ('/D' if os.name == 'nt' else '-D') + define + '="' + inc.as_posix() + '"'
    if os.name == 'nt':
        return [cxx, '/nologo', *cxxflags, define, str(FIXTURE), '/Fe' + str(exe), '/Fo' + str(folder) + os.sep]
    return [cxx, *cxxflags, define, str(FIXTURE), *[str(path) for path in link], '-o', str(exe)]


def run(argv, out, log):
    done = subprocess.run(argv, cwd=out, capture_output=True, text=True, timeout=300)
    output = (done.stdout + done.stderr)
    (out / log).write_text(output, encoding='utf-8')
    return done.returncode == 0, output


def build(out, label, text, cxx, cxxflags, link):
    """Build and run one fixture. Returns (ran, output): ran is False when the
    build failed."""
    folder = out / label
    folder.mkdir()
    inc = folder / 'trylock_extract.inc'
    inc.write_text(text, encoding='utf-8')
    exe = folder / ('fixture.exe' if os.name == 'nt' else 'fixture')
    argv = command(cxx, cxxflags, 'TRYLOCK_EXTRACT', inc, exe, folder, link)
    (folder / 'command.json').write_text(json.dumps(argv, indent=2), encoding='utf-8')
    ok, output = run(argv, folder, 'build.log')
    if not ok:
        return False, output[-1500:]
    _, output = run([str(exe)], folder, 'run.log')   # a failed assertion exits 1: the last line is the verdict
    return True, output.strip()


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
    report = {}
    report['compiler'] = cxx
    link = []
    if os.name != 'nt':
        # The compatibility layer is C: one object for every build of this run.
        obj = out / 'win32_compat.o'
        ok, output = run([cc, '-c', '-O1', str(COMPAT), '-o', str(obj)], out, 'win32_compat.log')
        if not ok:
            raise SystemExit('FAIL: runtime/platform/win32_compat.c did not compile\n' + output[-1500:])
        link = [obj]
    cxxflags = ['/std:c++17', '/EHsc', '/O1', '/W3', '/D_CRT_SECURE_NO_WARNINGS'] if os.name == 'nt' \
        else ['-std=c++17', '-O1', '-pthread']
    ok = True
    source = SOURCE.read_text(encoding='utf-8')
    text = extract(source)
    report['extract_sha256'] = hashlib.sha256(text.encode()).hexdigest()
    report['inputs'] = {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                        for path in (SOURCE, FIXTURE)}
    exe, output = build(out, 'production', text, cxx, cxxflags, link)
    report['production'] = dict(built=exe, output=output)
    print('production:\n' + output if exe else 'BUILD FAILED\n' + output)
    ok &= exe and output.splitlines()[-1:] == ['PASS']
    report['mutants'] = {}
    for name, (old, new) in MUTANTS.items():
        if text.count(old) != 1:
            raise SystemExit(f'Mutant {name}: expected one occurrence of its original text')
        exe, output = build(out, 'mutant-' + name, text.replace(old, new), cxx, cxxflags, link)
        killed = not exe or output.splitlines()[-1:] != ['PASS']
        report['mutants'][name] = dict(killed=killed, output=output)
        print(f'mutant {name}: ' + ('killed: ' + output.splitlines()[-1] if killed else 'SURVIVED'))
        ok &= killed
    (out / 'result.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    print('PASS' if ok else 'FAIL', out)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
