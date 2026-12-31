#!/usr/bin/env python3
"""Tests the direct-indexed low-address PPU lookup table and production slice.

Extracts the function registry and lookup slice from runtime/ppu/ppu_loader.cpp,
compiles runtime/ppu/tests/ppu_flat_lookup.cpp with runtime/ppu/ppu_flat_lookup.h,
and checks both the clean code and targeted source mutants.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'runtime/ppu/ppu_flat_lookup.h'
LOADER = ROOT / 'runtime/ppu/ppu_loader.cpp'
FIXTURE = ROOT / 'runtime/ppu/tests/ppu_flat_lookup.cpp'


def find_cxx():
    if os.name == 'nt':
        return os.environ.get('MV_CLANG') or shutil.which('clang-cl') or shutil.which('cl')
    return os.environ.get('CXX') or shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')


def extract_slice(loader_text):
    lines = loader_text.splitlines()
    reg_start = next(i for i, line in enumerate(lines) if line.startswith('#define PPU_HASH_BITS '))
    reg_end = next(i for i in range(reg_start, len(lines)) if lines[i] == '}') + 1
    lkp_start = next(i for i, line in enumerate(lines) if line.startswith('static ppu_fn ppu_lookup('))
    lkp_end = next(i for i in range(lkp_start, len(lines)) if lines[i] == '}') + 1
    return '\n'.join(lines[reg_start:reg_end] + [''] + lines[lkp_start:lkp_end]) + '\n'


def run_case(work, name, header_text, slice_text, cxx):
    case_dir = work / name
    case_dir.mkdir()
    (case_dir / 'ppu_flat_lookup.h').write_text(header_text, encoding='utf-8')
    inc = case_dir / 'slice.inc'
    inc.write_text(slice_text, encoding='utf-8')
    exe = case_dir / ('fixture.exe' if os.name == 'nt' else 'fixture')
    if os.name == 'nt':
        cmd = [cxx, '/nologo', '/std:c++17', '/EHsc', '/O2', '/W3',
               '/D_CRT_SECURE_NO_WARNINGS',
               f'/I{case_dir}',
               f'/DPPU_FLAT_SLICE="{inc.as_posix()}"',
               str(FIXTURE), f'/Fe{exe}', f'/Fo{case_dir}{os.sep}']
    else:
        cmd = [cxx, '-std=c++17', '-O2', '-Wall', '-Wextra', '-pthread',
               f'-I{case_dir}',
               f'-DPPU_FLAT_SLICE="{inc.as_posix()}"',
               str(FIXTURE), '-o', str(exe)]
    built = subprocess.run(cmd, cwd=case_dir, capture_output=True, text=True, timeout=180)
    if built.returncode != 0:
        return None, built.stdout + built.stderr
    ran = subprocess.run([str(exe)], cwd=case_dir, capture_output=True, text=True, timeout=60)
    out = ran.stdout + ran.stderr
    return (ran.returncode == 0 and 'PASS' in ran.stdout), out


def main():
    cxx = find_cxx()
    if not cxx:
        print('SKIP: no C++ compiler available', file=sys.stderr)
        return 0
    header_text = HEADER.read_text(encoding='utf-8')
    loader_text = LOADER.read_text(encoding='utf-8')
    if '#include "ppu_flat_lookup.h"' not in loader_text:
        raise SystemExit('FAIL: runtime/ppu/ppu_loader.cpp does not include ppu_flat_lookup.h')
    slice_text = extract_slice(loader_text)

    mutants = [
        ('header', 'allow-zero-slot',
         'return addr != 0u && (addr & PPU_FLAT_BAD_MASK) == 0u;',
         'return (addr & PPU_FLAT_BAD_MASK) == 0u;'),
        ('header', 'drop-align-mask',
         'static constexpr uint32_t PPU_FLAT_BAD_MASK = (~(PPU_FLAT_LIMIT - 1u)) | 3u;',
         'static constexpr uint32_t PPU_FLAT_BAD_MASK = (~(PPU_FLAT_LIMIT - 1u));'),
        ('header', 'drop-range-mask',
         'static constexpr uint32_t PPU_FLAT_BAD_MASK = (~(PPU_FLAT_LIMIT - 1u)) | 3u;',
         'static constexpr uint32_t PPU_FLAT_BAD_MASK = 3u;'),
        ('slice', 'skip-flat-insert',
         'if (g_fn[i] == nullptr) { g_addr[i] = a; g_fn[i] = fn; g_fn_count++;\n'
         '                                  ppu_flat_put(&g_fn_flat, a, (void*)fn); return; }',
         'if (g_fn[i] == nullptr) { g_addr[i] = a; g_fn[i] = fn; g_fn_count++; return; }'),
        ('slice', 'skip-flat-overwrite',
         'if (g_addr[i] == a) { g_fn[i] = fn; ppu_flat_put(&g_fn_flat, a, (void*)fn); return; }',
         'if (g_addr[i] == a) { g_fn[i] = fn; return; }'),
        ('slice', 'skip-flat-lookup',
         '    if (void* f = ppu_flat_get(&g_fn_flat, a)) return (ppu_fn)f;\n',
         ''),
    ]

    with tempfile.TemporaryDirectory(prefix='ppu_flat_lookup_') as tmp:
        work = Path(tmp)
        ok, out = run_case(work, 'clean', header_text, slice_text, cxx)
        if ok is not True:
            raise SystemExit(f'FAIL: clean fixture failed:\n{out}')
        for target, name, before, after in mutants:
            src = header_text if target == 'header' else slice_text
            if src.count(before) != 1:
                raise SystemExit(f'FAIL: mutant {name} anchor count != 1 ({src.count(before)})')
            mutated = src.replace(before, after, 1)
            h = mutated if target == 'header' else header_text
            s = mutated if target == 'slice' else slice_text
            mok, mout = run_case(work, f'mut_{name}', h, s, cxx)
            if mok is None:
                raise SystemExit(f'FAIL: mutant {name} did not compile:\n{mout}')
            if mok:
                raise SystemExit(f'FAIL: mutant {name} was not rejected:\n{mout}')

    print(f'PASS ppu_flat_lookup: clean fixture and {len(mutants)} mutants rejected ({Path(cxx).name})')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
