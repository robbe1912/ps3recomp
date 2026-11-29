#!/usr/bin/env python3
"""Check the host SPU task pool, its wiring and unsafe-policy mutants."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'runtime/spu/spu_task_pool.h'
FIXTURE = ROOT / 'tests/test_spu_task_pool.c'
MUTANTS = [
    ('queue-behind-busy-threads', 'if (pool->idle > pool->queued) {', 'if (pool->threads > pool->queued) {'),
    ('queue-without-idle-thread', 'if (pool->idle > pool->queued) {', 'if (pool->idle >= pool->queued) {'),
    ('no-retirement', '0, 0, 0, 0, 0, 0, (idle_ms), (stack_size) }', '0, 0, 0, 0, 0, 0, 1000000u, (stack_size) }'),
]


def audit(text):
    assert text.count('    if (spu_task_pool_enabled()) {') == 2
    assert text.count("v = e && e[0] == '1' && !e[1];") == 1
    assert 'spu_task_pool_submit_ex(&s_spu_task_pool, &j->pool_item, spu_async_pool_run, j, &nt)' in text
    assert 'spu_task_pool_submit(&s_spu_task_pool, &j->pool_item, spu_async_pool_run, j)' in text
    start = text.index('static void spu_async_pool_run(void* p)')
    end = text.index('#else', start)
    windows = text[start:end]
    assert 'static __declspec(thread) int t_guarantee;' in windows
    assert 'SetThreadStackGuarantee(&g); t_guarantee = 1;' in windows
    assert windows.index('spu_async_run((spu_async_job*)p);') < windows.index('spu_coh_forget_range((uintptr_t)lo, (uintptr_t)hi);')
    assert 'spu_mfc_forget_range((uintptr_t)lo, (uintptr_t)hi);' in windows


def main():
    cc = os.environ.get('CC') or shutil.which('clang-cl' if os.name == 'nt' else 'cc')
    assert cc, 'Set CC'
    msvc = Path(cc).name.lower() in {'cl', 'cl.exe', 'clang-cl', 'clang-cl.exe'}
    text = (ROOT / 'runtime/spu/spu_workload.c').read_text()
    audit(text)
    for before, after in [
        ('if (spu_task_pool_enabled()) {', 'if (1) {'),
        ("v = e && e[0] == '1' && !e[1];", 'v = e != NULL;'),
        ('spu_coh_forget_range((uintptr_t)lo, (uintptr_t)hi);', ''),
        ('spu_mfc_forget_range((uintptr_t)lo, (uintptr_t)hi);', ''),
    ]:
        try:
            audit(text.replace(before, after))
        except (AssertionError, ValueError):
            pass
        else:
            raise AssertionError('wiring mutant accepted: ' + before)
    header = HEADER.read_text()
    variants = [('actual', header)]
    for name, before, after in MUTANTS:
        assert header.count(before) == 2
        variants.append((name, header.replace(before, after)))
    with tempfile.TemporaryDirectory(prefix='ps3-spu-task-pool-') as tmp:
        for name, source in variants:
            folder = Path(tmp) / name
            folder.mkdir()
            (folder / 'spu_task_pool.h').write_text(source)
            binary = folder / ('test.exe' if os.name == 'nt' else 'test')
            if msvc:
                cmd = [cc, '/nologo', '/O2', '/std:c17', '/I' + str(folder), str(FIXTURE), '/Fo' + str(folder) + '/', '/Fe:' + str(binary)]
            else:
                cmd = [cc, '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I' + str(folder), str(FIXTURE), '-o', str(binary), '-pthread']
            subprocess.run(cmd, check=True, capture_output=True, text=True, cwd=folder)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            if name == 'actual':
                print(result.stdout, end='')
                assert result.returncode == 0, result.stderr
            else:
                assert result.returncode != 0, 'accepted mutant: ' + name
                print('PASS rejects ' + name)
    if msvc:
        subprocess.run([cc, '/nologo', '/Zs', '/std:c17', '/D_CRT_SECURE_NO_WARNINGS', '/W0', '/I' + str(ROOT / 'include'), str(ROOT / 'runtime/spu/spu_workload.c')], check=True)
    print('PASS pool wiring, four wiring mutants and three header mutants')


if __name__ == '__main__':
    main()
