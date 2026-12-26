#!/usr/bin/env python3
"""Compile and check the production compact vertex layout helpers."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
cc = os.environ.get('CC') or shutil.which('clang-cl' if os.name == 'nt' else 'cc')
assert cc, 'Set CC'
with tempfile.TemporaryDirectory(prefix='vp-layout-') as tmp:
    folder = Path(tmp)
    exe = folder / ('test.exe' if os.name == 'nt' else 'test')
    includes = [root / 'libs/video', root / 'include']
    fixture = root / 'libs/video/tests/test_vp_layout.c'
    if Path(cc).name.lower() in {'cl', 'cl.exe', 'clang-cl', 'clang-cl.exe'}:
        command = [cc, '/nologo', '/TC', '/std:c17', '/O2', '/Gy', '/Gw', *['/I' + str(p) for p in includes], str(fixture), '/Fo' + str(folder) + '/', '/Fe:' + str(exe), '/link', '/OPT:REF']
    else:
        command = [cc, '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror', *['-I' + str(p) for p in includes], str(fixture), '-o', str(exe)]
    subprocess.run(command, cwd=folder, check=True)
    subprocess.run([str(exe)], check=True, timeout=10)
