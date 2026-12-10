"""Statements of libs/spurs/cellSpurs.c for the SPURS fixtures.

tools/test_spurs_kick.py and tools/test_spurs_kernel_poll.py use this module.
Each takes statements of the production file libs/spurs/cellSpurs.c, writes
them into an include file and compiles a fixture with them. Windows builds
with clang-cl. On POSIX the compatibility layer runtime/platform/win32_compat.c
is one object of the build, so a fixture runs the same text as on Windows.
"""
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'libs/spurs/cellSpurs.c'
COMPAT = ROOT / 'runtime/platform/win32_compat.c'


def statement(source, start):
    """The text of one statement of the source. start occurs one time and
    starts on its own line. A statement without a block ends at its ';'. A
    block ends at the brace that closes it. For a struct declaration the
    declarator of the table follows that brace up to its ';'."""
    if source.count(start) != 1:
        raise SystemExit(f'Expected one occurrence of {start!r} in {SOURCE}')
    begin = source.index(start)
    if begin and source[begin - 1] != '\n':
        raise SystemExit(f'{start} must start on its own line')
    first_brace = source.index('{', begin)
    is_struct = '(' not in source[begin:first_brace]   # a function has a parameter list
    depth = 0
    index = begin
    while index < len(source):
        if source.startswith('//', index):
            index = source.index('\n', index)
        elif source.startswith('/*', index):
            index = source.index('*/', index) + 2
        elif source[index] in '"\'':
            index = source.index(source[index], index + 1) + 1
        elif source[index] == '{':
            depth += 1
        elif source[index] == '}':
            depth -= 1
            if depth == 0:
                end = index + 1
                if is_struct:
                    end = source.index(';', end) + 1
                return source[begin:end]
        elif source[index] == ';' and depth == 0:
            return source[begin:index + 1]
        index += 1
    raise SystemExit(f'No end for {start!r}')


def line(source, prefix):
    """The one line of the source that starts with prefix."""
    found = [text for text in source.splitlines() if text.startswith(prefix)]
    if len(found) != 1:
        raise SystemExit(f'Expected one line that starts with {prefix!r} in {SOURCE}')
    return found[0]


def windows_branch(text):
    """The #ifdef _WIN32 branches of text. Other conditionals stay."""
    out, stack = [], []
    for item in text.split('\n'):
        stripped = item.strip()
        if stripped == '#ifdef _WIN32':
            stack.append(True)
        elif stripped == '#else' and stack:
            stack[-1] = False
        elif stripped == '#endif' and stack:
            stack.pop()
        elif all(stack):
            out.append(item)
    if stack:
        raise SystemExit('An #ifdef _WIN32 of the extracted text has no #endif')
    return '\n'.join(out)


def compilers():
    """The C++ compiler of this host and, on POSIX, its C compiler. Each one
    is None where the host has none."""
    if os.name == 'nt':
        return os.environ.get('MV_CLANG') or os.environ.get('CLANG_CL') or _which('clang-cl'), None
    cxx = os.environ.get('CXX') or _which('c++') or _which('g++') or _which('clang++')
    return cxx, os.environ.get('CC') or _which('cc')


def _which(name):
    import shutil
    return shutil.which(name)


def compat_object(out, cc):
    """runtime/platform/win32_compat.c as one object for the builds of one
    run. Nothing on Windows."""
    if os.name == 'nt':
        return []
    obj = out / 'win32_compat.o'
    done = subprocess.run([cc, '-c', '-O1', str(COMPAT), '-o', str(obj)],
                          capture_output=True, text=True, timeout=110)
    output = done.stdout + done.stderr
    (out / 'win32_compat.log').write_text(output, encoding='utf-8')
    if done.returncode:
        raise SystemExit('FAIL: runtime/platform/win32_compat.c did not compile\n' + output[-1500:])
    return [obj]


def build(out, label, text, macro, fixture, cxx, link=(), args=()):
    """Build and run one fixture with args. text goes into the include file that
    the fixture reads through macro. Returns (passed, verdict, output). passed
    is None when the build failed, and False when the run timed out. The
    verdict is the last stdout line."""
    folder = out / label
    folder.mkdir()
    inc = folder / (label + '.inc')
    inc.write_text(text, encoding='utf-8')
    exe = folder / ('fixture.exe' if os.name == 'nt' else 'fixture')
    define = ('/D' if os.name == 'nt' else '-D') + macro + '="' + inc.as_posix() + '"'
    if os.name == 'nt':
        command = [cxx, '/nologo', '/std:c++17', '/EHsc', '/O1', '/W3', '/experimental:c11atomics',
                   '/D_CRT_SECURE_NO_WARNINGS', define, str(fixture), '/Fe' + str(exe),
                   '/Fo' + str(folder) + os.sep]
    else:
        command = [cxx, '-std=c++17', '-O1', '-pthread', define, str(fixture),
                   *[str(path) for path in link], '-o', str(exe)]
    (folder / 'command.json').write_text(json.dumps(command, indent=2), encoding='utf-8')
    try:
        built = subprocess.run(command, cwd=folder, capture_output=True, text=True, timeout=110)
    except subprocess.TimeoutExpired:
        built = None
    output = '' if built is None else built.stdout + built.stderr
    (folder / 'build.log').write_text(output, encoding='utf-8')
    if built is None or built.returncode:
        return None, 'BUILD FAILED', output[-1500:]
    try:
        ran = subprocess.run([str(exe), *args], cwd=folder, capture_output=True, text=True, timeout=25)
    except subprocess.TimeoutExpired:
        return False, 'TIMEOUT after 25 s', ''
    (folder / 'run.log').write_text(ran.stdout + ran.stderr, encoding='utf-8')
    output = (ran.stdout + ran.stderr).strip()
    lines = ran.stdout.strip().splitlines()
    verdict = lines[-1] if lines else '(no output)'
    return ran.returncode == 0 and verdict == 'PASS', verdict, output


def run_mutants(out, report, text, macro, fixture, cxx, link, mutants, modes):
    """Build and run each mutant in each mode. A mutant that does not build
    proves nothing."""
    for name, (old, new) in mutants.items():
        if text.count(old) != 1:
            raise SystemExit(f'Mutant {name}: expected one occurrence of its original text, '
                             f'found {text.count(old)}')
        report['mutants'][name] = {}
        for mode in modes:
            passed, verdict, output = build(out, f'mutant-{name}-{mode}', text.replace(old, new),
                                             macro, fixture, cxx, link, (mode,))
            report['mutants'][name][mode] = dict(built=passed is not None, killed=passed is False,
                                                 verdict=verdict, output=output)
    for name, modes_ in report['mutants'].items():
        results = [modes_[mode] for mode in modes_]
        built = all(r['built'] for r in results)
        killed = built and all(r['killed'] for r in results)
        print(f'mutant {name}: ' + ('BUILD FAILED' if not built else 'killed' if killed else 'SURVIVED'))
    return all(r['built'] and r['killed'] for modes_ in report['mutants'].values() for r in modes_.values())
