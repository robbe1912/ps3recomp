#!/usr/bin/env python3
"""Check real write-watch and selected production consumers with authored data."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TOKEN = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[{}]', re.S)


def function(path: str, name: str) -> str:
    source = (ROOT / path).read_text(encoding='utf-8')
    found = re.search(r'^([^\n]*\b' + re.escape(name) + r'\([^;]*?\)\s*)\{', source, re.M)
    if not found:
        raise ValueError(f'Cannot locate {name} in {path}')
    depth = 1
    for token in TOKEN.finditer(source, found.end()):
        if token.group() == '{':
            depth += 1
        elif token.group() == '}':
            depth -= 1
            if depth == 0:
                return source[found.start():token.end()]
    raise ValueError(f'Cannot close {name} in {path}')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc')
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    out = args.out or Path(tempfile.mkdtemp(prefix='ps3recomp-watch-'))
    out.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    if os.name == 'nt':
        sys.path.insert(0, str(ROOT))
        from tools.msvc_env import environ
        env = environ()
    cc = args.cc or shutil.which('clang-cl' if os.name == 'nt' else 'cc', path=env.get('PATH'))
    if not cc:
        parser.error('A C compiler is required')
    env['PS3RECOMP_VM_WRITE_WATCH'] = '1'
    env['PS3RECOMP_VM_WRITE_WATCH_STRICT'] = '1'
    env['PS3RECOMP_VM_PRESERVE_POOL_MB'] = '1'
    results = []

    def run(label: str, command: list[str], override: dict[str, str | None] | None = None) -> None:
        case_env = {k: v for k, v in {**env, **(override or {})}.items() if v is not None}
        process = subprocess.run(command, cwd=out, env=case_env,
                                 capture_output=True, text=True, timeout=8)
        results.append(dict(case=label, command=command, returncode=process.returncode,
                            stdout=process.stdout, stderr=process.stderr))
        (out / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
        print(('PASS ' if process.returncode == 0 else 'FAIL ') + label)
        if process.returncode:
            print(process.stdout + process.stderr)
            raise RuntimeError(label)
        if process.stdout:
            print(process.stdout.strip())

    def compile_case(label: str, source: Path, watch: bool = True) -> Path:
        exe = out / (label + ('.exe' if os.name == 'nt' else ''))
        sources = [str(source)]
        if watch:
            sources.append(str(ROOT / 'runtime/memory/vm_watch.c'))
        if os.name == 'nt':
            command = [cc, '/nologo', '/std:c11', '/O1', '/D_CRT_SECURE_NO_WARNINGS',
                       '/I' + str(ROOT), '/I' + str(ROOT / 'include'), *sources, '/Fe:' + str(exe),
                       '/link', 'Ws2_32.lib', 'Bcrypt.lib']
        else:
            command = [cc, '-std=c11', '-D_GNU_SOURCE', '-O1', '-I', str(ROOT),
                       '-I', str(ROOT / 'include'), *sources, '-pthread', '-o', str(exe)]
        run('compile ' + label, command)
        return exe

    off = out / 'hooks_off.c'
    off.write_text('''#include "runtime/memory/vm.h"
#include <assert.h>
#ifndef _WIN32
#include <unistd.h>
#endif
uint8_t* vm_base; uint32_t ppu_vm_size, ppu_hle_inject_base;
int main(void) {
#ifdef _WIN32
SYSTEM_INFO si; GetSystemInfo(&si);
uint32_t pg = si.dwPageSize;
vm_base = VirtualAlloc(NULL, pg * 4, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
uint32_t pg = (uint32_t)sysconf(_SC_PAGESIZE);
vm_base = mmap(NULL, pg * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
assert(vm_base != MAP_FAILED);
#endif
assert(vm_base); ppu_vm_size = pg * 4;
assert(vm_commit(pg, pg) == CELL_OK);
assert(vm_protect(pg, pg, 1, 0, 0) == CELL_OK);
assert(vm_protect(pg, pg, 1, 1, 0) == CELL_OK);
vm_base[pg] = 19; assert(vm_base[pg] == 19);
return 0;
}
''', encoding='utf-8')
    off_exe = compile_case('hooks_off', off, watch=False)
    run('optional hooks without watch linkage', [str(off_exe)])
    core = compile_case('watch_core', ROOT / 'tests/test_vm_write_watch.c')
    # The upstream off mode requires the option to be unset, not set to 0.
    run('disabled watch', [str(core), 'off'], {'PS3RECOMP_VM_WRITE_WATCH': None})
    run('write, kernel and protection boundaries', [str(core)])
    if os.name == 'nt':
        template = (ROOT / 'tests/vm_write_watch_consumers.c.in').read_text(encoding='utf-8')
        replacements = {
            '@FILE_READER@': function('libs/filesystem/cellFsUtility.c', 'cellFsUtilReadFile'),
            '@SSL_RANDOM@': function('libs/network/cellSsl.c', 'cellSslGetRandomNumber'),
            '@DMA_COMMIT@': function('runtime/spu/spu_dma.h', 'mfc_ea_range_committed'),
        }
        authored = out / 'authored.bin'
        authored.write_bytes(bytes((i * 13 + 5) & 255 for i in range(8192)))
        for host in ['templates/project/main.cpp', 'runtime/ppu/tests/boot_main.cpp']:
            case = template
            for key, value in replacements.items():
                case = case.replace(key, value)
            case = case.replace('@COMMIT_HANDLER@', function(host, 'vm_commit_veh').replace('nullptr', 'NULL'))
            label = 'template_consumers' if host.startswith('templates/') else 'boot_consumers'
            source = out / (label + '.c')
            source.write_text(case, encoding='utf-8')
            exe = compile_case(label, source)
            run(label, [str(exe), str(authored)])
    else:
        print('LIMIT Windows host and BCrypt consumers are not run on this host')
    print('Evidence:', out / 'results.json')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
