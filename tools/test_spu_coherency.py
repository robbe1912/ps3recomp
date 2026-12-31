#!/usr/bin/env python3
"""Compile and run SPU lock-line coherency and cellSyncMutex tests with mutants."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
COH_SRC = ROOT / 'runtime/spu/spu_coherency.c'
SYNC_SRC = ROOT / 'libs/sync/cellSync.c'
CHAN_SRC = ROOT / 'runtime/spu/spu_channels.c'
TEST_SRC = ROOT / 'runtime/spu/tests/test_spu_coherency.c'
GUEST_SYNC = ROOT / 'runtime/memory/guest_read_sync.c'

MUTANTS = (
    ('skip-active-mask-set', 'coh',
     's_coh_active_mask |= (1u << free_slot);',
     '(void)free_slot;', 1, False),
    ('wrong-line-compare', 'coh',
     '    while (m) {\n'
     '        unsigned i = coh_ctz32(m);\n'
     '        m &= m - 1u;\n'
     '        if (s_coh_resv_line[i] != line) continue;\n'
     '        spu_context* c = s_coh_ctxs[i];\n'
     '        if (!c) {\n'
     '            s_coh_active_mask &= ~(1u << i);\n'
     '            continue;\n'
     '        }\n'
     '        if (c->resv_valid',
     '    while (m) {\n'
     '        unsigned i = coh_ctz32(m);\n'
     '        m &= m - 1u;\n'
     '        if (s_coh_resv_line[i] == line) continue;\n'
     '        spu_context* c = s_coh_ctxs[i];\n'
     '        if (!c) {\n'
     '            s_coh_active_mask &= ~(1u << i);\n'
     '            continue;\n'
     '        }\n'
     '        if (c->resv_valid', 1, False),
    ('clear-self-bit-in-except', 'coh',
     'if ((const void*)c == self) continue;',
     'if ((const void*)c == self) { s_coh_active_mask &= ~(1u << i); continue; }', 1, False),
    ('skip-clear-resv', 'coh',
     '        if (s_coh_ctxs[i] == ctx) {\n'
     '            s_coh_active_mask &= ~(1u << i);\n'
     '            return;\n'
     '        }',
     '        if (s_coh_ctxs[i] == ctx) {\n'
     '            return;\n'
     '        }', 1, False),
    ('skip-unregister-mask-clear', 'coh',
     '            s_coh_ctxs[i] = NULL;\n'
     '            s_coh_resv_line[i] = 0;\n'
     '            s_coh_active_mask &= ~(1u << i);\n'
     '            spu_lockline_unlock();',
     '            s_coh_ctxs[i] = NULL;\n'
     '            s_coh_resv_line[i] = 0;\n'
     '            spu_lockline_unlock();', 1, False),
    ('skip-overflow-notify', 'coh',
     'if (s_coh_overflow) coh_notify_overflow(line, NULL);',
     '(void)s_coh_overflow;', 1, False),
    ('skip-lazy-clear', 'coh',
     '            spu_ch_wake(c);\n'
     '        } else if (!c->resv_valid) {\n'
     '            s_coh_active_mask &= ~(1u << i);\n'
     '        }\n'
     '    }\n'
     '    if (s_coh_overflow) coh_notify_overflow(line, NULL);',
     '            spu_ch_wake(c);\n'
     '        } else if (!c->resv_valid) {\n'
     '        }\n'
     '    }\n'
     '    if (s_coh_overflow) coh_notify_overflow(line, NULL);', 1, False),
    ('skip-sync-pause', 'sync',
     '        SYNC_PAUSE();\n'
     '        if (++spins >= 256)',
     '        if (++spins >= 256)', 1, True),
)


def pick_compiler():
    if os.name == 'nt':
        for candidate in (os.environ.get('CC'), 'clang-cl', 'cl'):
            if candidate and shutil.which(candidate):
                return shutil.which(candidate), True
        raise SystemExit('clang-cl or cl is required on Windows')
    cc = os.environ.get('CC', 'cc')
    resolved = shutil.which(cc)
    if not resolved:
        raise SystemExit(f'C compiler not found: {cc}')
    return resolved, False


def normalize_lf(text):
    return text.replace('\r\n', '\n')


def apply_mutant(text, old, new, expected_count, name):
    count = text.count(old)
    if count != expected_count:
        raise SystemExit(f'Mutant {name}: expected {expected_count} match(es), found {count}')
    return text.replace(old, new)


def compile_standalone(cc, is_msvc, tmp):
    inc = [ROOT / 'include', ROOT / 'runtime/spu', ROOT / 'libs/sync']
    if not is_msvc:
        inc.append(ROOT / 'runtime/platform')
    for label, src, syntax_only in (
        ('spu_coherency.c', COH_SRC, False),
        ('cellSync.c', SYNC_SRC, False),
        ('spu_channels.c', CHAN_SRC, True),
    ):
        obj = tmp / (label.replace('.', '_') + '.obj')
        if is_msvc:
            cmd = [cc, '/nologo', '/TC', '/std:c17', '/O2', '/W3',
                   '/D_CRT_SECURE_NO_WARNINGS']
            for d in inc:
                cmd.append('/I' + str(d))
            if syntax_only:
                cmd += ['/Zs', str(src)]
            else:
                cmd += ['/c', str(src), '/Fo' + str(obj)]
        else:
            cmd = [cc, '-std=gnu17', '-O2', '-D_GNU_SOURCE']
            if not syntax_only:
                cmd += ['-Wall', '-Wextra', '-Werror']
            for d in inc:
                cmd.append('-I' + str(d))
            if syntax_only:
                cmd += ['-fsyntax-only', str(src)]
            else:
                cmd += ['-c', str(src), '-o', str(obj)]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        if res.returncode != 0:
            raise SystemExit(
                f'Standalone compile failed for {label} ({cc}):\n'
                f'{res.stdout}\n{res.stderr}'
            )
        print(f'compile/{label}: PASS')


def build_and_run_case(cc, is_msvc, tmp, name, coh_text, sync_text, hook_pause):
    case_dir = tmp / name
    spu_dir = case_dir / 'runtime/spu'
    tests_dir = spu_dir / 'tests'
    ppu_dir = case_dir / 'runtime/ppu'
    sync_dir = case_dir / 'libs/sync'
    for d in (tests_dir, ppu_dir, sync_dir):
        d.mkdir(parents=True, exist_ok=True)

    (spu_dir / 'spu_coherency.c').write_text(coh_text, encoding='utf-8', newline='\n')
    (sync_dir / 'cellSync.c').write_text(sync_text, encoding='utf-8', newline='\n')
    ppu_mem = (ROOT / 'runtime/ppu/ppu_memory.h').resolve().as_posix()
    (ppu_dir / 'ppu_memory.h').write_text(f'#include "{ppu_mem}"\n', encoding='utf-8', newline='\n')
    test_file = tests_dir / 'test_spu_coherency.c'
    test_file.write_bytes(TEST_SRC.read_bytes())

    exe = case_dir / ('test_spu_coherency.exe' if is_msvc else 'test_spu_coherency')
    incs = [ROOT / 'include', ROOT / 'runtime/spu', ROOT / 'libs/sync']
    if is_msvc:
        cmd = [cc, '/nologo', '/TC', '/std:c17', '/O2', '/UNDEBUG',
               '/D_CRT_SECURE_NO_WARNINGS']
        if hook_pause:
            cmd.append('/DSPU_COH_TEST_HOOK_PAUSE')
        for d in incs:
            cmd.append('/I' + str(d))
        cmd += [str(test_file), str(GUEST_SYNC), '/Fe' + str(exe)]
    else:
        cmd = [cc, '-std=gnu17', '-O2', '-UNDEBUG', '-Wall', '-Wextra', '-Werror', '-pthread']
        if hook_pause:
            cmd.append('-DSPU_COH_TEST_HOOK_PAUSE')
        for d in incs:
            cmd.append('-I' + str(d))
        cmd += [str(test_file), str(GUEST_SYNC), '-o', str(exe)]

    comp = subprocess.run(cmd, cwd=case_dir, capture_output=True, text=True, timeout=120)
    if comp.returncode != 0:
        raise SystemExit(
            f'Build failed for case {name}:\n{comp.stdout}\n{comp.stderr}'
        )
    run = subprocess.run([str(exe)], cwd=case_dir, capture_output=True, text=True, timeout=60)
    return run.returncode, run.stdout, run.stderr


def main():
    cc, is_msvc = pick_compiler()
    coh_base = normalize_lf(COH_SRC.read_text(encoding='utf-8'))
    sync_base = normalize_lf(SYNC_SRC.read_text(encoding='utf-8'))

    with tempfile.TemporaryDirectory(prefix='spu-coh-fast-') as tmp_str:
        tmp = Path(tmp_str)
        compile_standalone(cc, is_msvc, tmp)

        for label, hook in (('production', False), ('production-pause-hook', True)):
            rc, out, err = build_and_run_case(cc, is_msvc, tmp, label, coh_base, sync_base, hook)
            if rc != 0:
                raise SystemExit(f'{label} FAILED (rc={rc}):\n{out}\n{err}')
            summary = out.strip().splitlines()[-1] if out.strip() else ''
            print(f'{label}: PASS ({summary})')

        for name, target, old, new, count, hook in MUTANTS:
            coh_text = coh_base
            sync_text = sync_base
            if target == 'coh':
                coh_text = apply_mutant(coh_base, old, new, count, name)
            else:
                sync_text = apply_mutant(sync_base, old, new, count, name)
            rc, out, err = build_and_run_case(cc, is_msvc, tmp, 'mut-' + name, coh_text, sync_text, hook)
            if rc == 0:
                raise SystemExit(f'Mutant {name} SURVIVED unexpectedly!\n{out}\n{err}')
            first_fail = next((ln for ln in err.splitlines() if ln.startswith('FAIL:')), '')
            print(f'mutant/{name}: KILLED (rc={rc}, {first_fail})')

    print(f'ALL PASS ({len(MUTANTS)} mutants killed) with {cc}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
