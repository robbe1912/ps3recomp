"""Build and run the lightweight mutex fixtures of runtime/ppu/tests.

Two tests use this module: test_lwmutex_trylock_busy.py and
test_lwmutex_fast_path.py. Each takes statements of the production file
runtime/ppu/ppu_sysprx.cpp, writes them into an include file and compiles a
fixture with them. Windows builds with clang-cl. On POSIX the compatibility
layer runtime/platform/win32_compat.c is one object of every build, so a
fixture runs the same text as on Windows.

The production file guards the state word path with #ifdef _WIN32. The other
hosts keep the semaphore path under #else. branch() keeps the lines of one
path: a fixture then compiles one path on every host, and the text of a
mutant has one occurrence.
"""
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'runtime/ppu/ppu_sysprx.cpp'
COMPAT = ROOT / 'runtime/platform/win32_compat.c'


def branch(text, windows):
    """The lines of one path of text: the #ifdef _WIN32 branches, or the #else
    branches. The three guard lines go. Other lines stay."""
    out, stack = [], []
    for line in text.split('\n'):
        stripped = line.strip()
        if stripped == '#ifdef _WIN32':
            stack.append(True)
        elif stripped == '#else' and stack:
            stack[-1] = False
        elif stripped == '#endif' and stack:
            stack.pop()
        elif stripped.startswith(('#if', '#else', '#elif', '#endif')):
            raise SystemExit(f'Unexpected conditional in the extracted text: {stripped}')
        elif all(taken == windows for taken in stack):
            out.append(line)
    if stack:
        raise SystemExit('An #ifdef _WIN32 of the extracted text has no #endif')
    return '\n'.join(out)


def compilers():
    """The C++ compiler of this host and, on POSIX, its C compiler. Each one
    is None where the host has none."""
    if os.name == 'nt':
        return os.environ.get('MV_CLANG') or shutil.which('clang-cl'), None
    cxx = os.environ.get('CXX') or shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')
    return cxx, os.environ.get('CC') or shutil.which('cc')


def compat_object(out, cc):
    """runtime/platform/win32_compat.c as one object for the builds of one
    run. Nothing on Windows."""
    if os.name == 'nt':
        return []
    obj = out / 'win32_compat.o'
    done = subprocess.run([cc, '-c', '-O1', str(COMPAT), '-o', str(obj)], capture_output=True, text=True, timeout=300)
    output = done.stdout + done.stderr
    (out / 'win32_compat.log').write_text(output, encoding='utf-8')
    if done.returncode:
        raise SystemExit('FAIL: runtime/platform/win32_compat.c did not compile\n' + output[-1500:])
    return [obj]


def build(out, label, text, macro, fixture, cxx, link=()):
    """Build and run one fixture. text goes into the include file that the
    fixture reads through macro. Returns (passed, verdict, output). passed is
    None when the build failed, and False when the run timed out."""
    folder = out / label
    folder.mkdir()
    inc = folder / (label + '.inc')
    inc.write_text(text, encoding='utf-8')
    exe = folder / ('fixture.exe' if os.name == 'nt' else 'fixture')
    define = ('/D' if os.name == 'nt' else '-D') + macro + '="' + inc.as_posix() + '"'
    if os.name == 'nt':
        command = [cxx, '/nologo', '/std:c++17', '/EHsc', '/O1', '/W3', '/D_CRT_SECURE_NO_WARNINGS',
                   define, str(fixture), '/Fe' + str(exe), '/Fo' + str(folder) + os.sep]
    else:
        command = [cxx, '-std=c++17', '-O1', '-pthread', define, str(fixture),
                   *[str(path) for path in link], '-o', str(exe)]
    (folder / 'command.json').write_text(json.dumps(command, indent=2), encoding='utf-8')
    try:
        built = subprocess.run(command, cwd=folder, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        built = None
    output = '' if built is None else built.stdout + built.stderr
    (folder / 'build.log').write_text(output, encoding='utf-8')
    if built is None or built.returncode:
        return None, 'BUILD FAILED', output[-1500:]
    try:
        ran = subprocess.run([str(exe)], cwd=folder, capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return False, 'TIMEOUT after 120 s', ''
    (folder / 'run.log').write_text(ran.stdout + ran.stderr, encoding='utf-8')
    output = (ran.stdout + ran.stderr).strip()
    lines = ran.stdout.strip().splitlines()
    verdict = lines[-1] if lines else '(no output)'
    # The verdict is the last stdout line with exit code 0. The diagnostics of
    # the production code go to stderr, also after the last stdout line.
    return ran.returncode == 0 and verdict == 'PASS', verdict, output
