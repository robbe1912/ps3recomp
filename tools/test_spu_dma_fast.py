#!/usr/bin/env python3
"""Value oracle for SPU_DMA_FAST, the short host path of a plain PUT or GET.

The fixture (runtime/spu/tests/test_spu_dma_fast.c) issues the command
sequence of cellDmaLargeCmd through the MFC channels and prints a digest of
the state after each case. This driver builds the fixture from this tree,
runs it with the switch off (default) and on (fast), and compares the two
outputs. With --base it also builds the fixture from a tree without the
change (reference) and compares it with the default run. With the job dump on,
the dump files must be equal after the time fields and the addresses are
masked.

Mutants prove that the comparison sees a wrong short path. Each mutant
changes one rule of a copy of this tree. Its fast run must report a failed
case: a model error of the fixture, or a digest that differs from the default
run. A build failure and a crash before the first failed case do not count.

Nothing here measures frame time.
"""
import argparse
import csv
import hashlib
import json
import os
import shutil
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NAMES = ['spu_drain.c', 'spu_lockstep.c', 'spu_coherency.c',
         'spu_workload.c', 'spurs_policy.c', 'spurs_job.c', 'spu_tsp_weak.c',
         'spu_vm_pagemap.c', 'spurs_policy_blob_weak.c', 'spu_interp.c',
         'spu_float_simd.c', 'spu_task_lifecycle.c']
FIXTURE = Path('runtime/spu/tests/test_spu_dma_fast.c')
DMA_H = 'runtime/spu/spu_dma.h'
CHANNELS_C = 'runtime/spu/spu_channels.c'
SWITCH = 'SPU_DMA_FAST'
# Each run: a name and the options it adds. The fixture prints one digest
# per case; the runs differ only in the options.
RUNS = [
    ('plain', {}),
    ('limit', {'SPU_DMA_REPEAT_LIMIT': '4'}),
    ('ipm', {'SPU_INPLACE_MERGE': '1', 'SPU_INPLACE_MERGE_IMAGES': '2'}),
    ('lax', {'SPU_DMA_LAX': '1'}),
    ('diag', {'SPU_DMACHK': '1', 'SPU_CMDHIST': '1', 'SPU_STACKEA_WATCH': '1',
              'SPU_DMA_RANGE': '0x10000-0x180000', 'SPU_WATCHEA': '1',
              'SPU_MFC_TRACE': '1'}),
    ('dump', {'SPU_JOB_DUMP': '2:0x1800:8:1:{dump}'}),
]
# Masked fields of a job dump file: [lo, hi) in the header and in a payload.
DUMP_HEADER_MASK = [(0x20, 0x24), (0x28, 0x30), (0x50, 0x68)]
DUMP_RECORD_MASK = {1: [(0x28, 0x30)], 2: [(0x18, 0x20)], 4: [(0x18, 0x20)],
                    5: [(0x30, 0x38)]}


class Failure(Exception):
    pass


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def tree_key(tree):
    """Hash of all C sources and headers that a build of this tree can use."""
    digest = hashlib.sha256()
    for rel in ('runtime/spu', 'runtime/platform', 'runtime/memory', 'include'):
        files = [p for p in (tree / rel).rglob('*')
                 if p.suffix in ('.c', '.h', '.inc') and 'tests' not in p.parts]
        for path in sorted(files):
            digest.update(str(path.relative_to(tree)).encode())
            digest.update(sha(path).encode())
    return digest.hexdigest()


def wait_quiet_host(report):
    """Windows: compile only while the game of this host does not run."""
    if os.name != 'nt':
        return
    while True:
        rows = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq ms1_recomp.exe',
                               '/FO', 'CSV', '/NH'], text=True, capture_output=True,
                              check=True).stdout
        busy = any(row and row[0].lower() == 'ms1_recomp.exe'
                   for row in csv.reader(rows.splitlines()))
        if not busy:
            return
        report.setdefault('waits', []).append(time.time())
        print('SPU_DMA_FAST oracle: the game runs; wait 60 s before a compile',
              flush=True)
        time.sleep(60)


def compile_(command, report):
    wait_quiet_host(report)
    result = subprocess.run(list(map(str, command)), capture_output=True, text=True,
                            timeout=600)
    report['commands'].append({'argv': list(map(str, command)),
                               'returncode': result.returncode,
                               'stdout': result.stdout, 'stderr': result.stderr})
    if result.returncode:
        raise Failure('compile failed\n' + result.stdout[-4000:] + result.stderr[-4000:])


class Builder:
    def __init__(self, out, report):
        self.out = out
        self.report = report
        self.windows = os.name == 'nt'
        self.compiler = (os.environ.get('MV_CLANG') or shutil.which('clang-cl')
                         if self.windows else os.environ.get('CC') or shutil.which('cc'))
        if not self.compiler:
            raise Failure('clang-cl and the Visual Studio developer environment are '
                          'required' if self.windows else 'C compiler required')
        self.objects = {}

    def compile(self, sources, includes, objdir, key):
        """Compile sources to objects. Sources of a tree compiled earlier are
        skipped. key: tree_key of the tree, because a source includes headers
        of its tree."""
        objdir.mkdir(parents=True, exist_ok=True)
        cache = (key, tuple(Path(p).name for p in sources))
        done = self.objects.get(cache)
        if done and all(Path(p).exists() for p in done):
            return done
        objects = []
        for source in sources:
            obj = objdir / (source.stem + ('.obj' if self.windows else '.o'))
            if self.windows:
                command = [self.compiler, '/nologo', '/TC', '/std:c17', '/O1', '/UNDEBUG',
                           '/MDd', *['/I' + str(p) for p in includes], '/c', str(source),
                           '/Fo' + str(obj)]
            else:
                command = [self.compiler, '-std=gnu17', '-O1', '-UNDEBUG',
                           *['-I' + str(p) for p in includes], '-pthread', '-c', str(source),
                           '-o', str(obj)]
            compile_(command, self.report)
            objects.append(obj)
        self.objects[cache] = objects
        return objects

    def link(self, objects, binary):
        if self.windows:
            command = [self.compiler, '/nologo', *map(str, objects), '/Fe' + str(binary),
                       '/link', 'Synchronization.lib']
        else:
            command = [self.compiler, *map(str, objects), '-pthread', '-lm', '-o', str(binary)]
        compile_(command, self.report)
        return binary

    def build(self, tree, label, fixture=None):
        """Build the fixture from tree. The common sources compile once per
        content; a mutant reuses them. fixture: the fixture source, when the
        tree has none (a tree without the change)."""
        spu = tree / 'runtime/spu'
        includes = [tree / 'include', spu, tree / 'runtime/platform']
        common = [spu / n for n in NAMES] + [tree / 'runtime/platform/win32_compat.c',
                                             tree / 'runtime/memory/guest_read_sync.c']
        key = tree_key(tree)
        self.report.setdefault('trees', {})[label] = key
        objects = self.compile(common, includes, self.out / ('obj-common-' + label), key)
        fixture = self.compile([Path(fixture) if fixture else tree / FIXTURE], includes,
                               self.out / ('obj-fixture-' + label), key)
        return self.link(objects + fixture,
                         self.out / ('dma-fast-' + label + ('.exe' if self.windows else '')))


def run_fixture(binary, name, options, out, label, report, modes):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_', 'LBP_', 'GH3_'))}
    dump = None
    for key, value in options.items():
        if '{dump}' in value:
            dump = out / f'dump-{label}-{name}'
            dump.mkdir()
            value = value.replace('{dump}', str(dump))
        env[key] = value
    try:
        result = subprocess.run([str(binary), modes], env=env, cwd=str(out), text=True,
                                capture_output=True, timeout=600)
    except subprocess.TimeoutExpired as expired:
        def captured(part):
            return part.decode(errors='replace') if isinstance(part, bytes) else (part or '')
        (out / f'run-{label}-{name}.stdout').write_text(captured(expired.stdout))
        (out / f'run-{label}-{name}.stderr').write_text(captured(expired.stderr))
        report['runs'].append({'label': label, 'name': name, 'returncode': 'timeout',
                               'stdout_lines': 0, 'stderr_bytes': 0})
        raise Failure(f'{label}/{name}: no exit within 600 s')
    report['runs'].append({'label': label, 'name': name, 'returncode': result.returncode,
                           'stdout_lines': len(result.stdout.splitlines()),
                           'stderr_bytes': len(result.stderr)})
    (out / f'run-{label}-{name}.stdout').write_text(result.stdout)
    (out / f'run-{label}-{name}.stderr').write_text(result.stderr)
    if result.returncode:
        raise Failure(f'{label}/{name}: exit code {result.returncode}\n' + result.stderr[-4000:])
    lines = result.stdout.splitlines()
    if not lines or not lines[-1].startswith('SUMMARY '):
        raise Failure(f'{label}/{name}: no summary\n' + result.stderr[-4000:])
    if dump:
        files = sorted(dump.glob('job_*.bin'))
        lines += [f'DUMP {path.name} {masked_digest(path)}' for path in files] or ['DUMP none']
    return lines, result.stdout


def masked_digest(path):
    """Digest of a job dump file without time fields, thread id and pointers."""
    data = bytearray(path.read_bytes())
    for lo, hi in DUMP_HEADER_MASK:
        data[lo:hi] = bytes(hi - lo)
    at = 192
    while at + 16 <= len(data):
        tag = int.from_bytes(data[at:at + 4], 'little')
        size = int.from_bytes(data[at + 4:at + 8], 'little')
        for lo, hi in DUMP_RECORD_MASK.get(tag, []):
            data[at + 16 + lo:at + 16 + hi] = bytes(hi - lo)
        at += 16 + size
    return hashlib.sha256(data).hexdigest()[:16]


def mutate(tree, copy, edits):
    """Copy the sources of tree to copy, then apply (file, old, new) text
    edits."""
    for rel in ('runtime', 'include', 'libs'):
        shutil.copytree(tree / rel, copy / rel,
                        ignore=shutil.ignore_patterns('out_*', 'tests', '__pycache__'))
    (copy / FIXTURE).parent.mkdir(parents=True)
    shutil.copy(tree / FIXTURE, copy / FIXTURE)
    for rel, old, new in edits:
        path = copy / rel
        crlf = b'\r\n' in path.read_bytes()
        text = path.read_bytes().decode('utf-8').replace('\r\n', '\n')
        if text.count(old) != 1:
            raise Failure(f'mutant {rel}: pattern found {text.count(old)} times: {old!r}')
        text = text.replace(old, new)
        path.write_bytes((text.replace('\n', '\r\n') if crlf else text).encode('utf-8'))
    return copy


# Each mutant: a name, the edits, the runs that must report a failed case,
# and what it breaks.
MUTANTS = [
    ('overrun', [(DMA_H,
                  '    if ((uint64_t)lsa + (uint64_t)size > (uint64_t)SPU_LS_SIZE)\n'
                  '        return 0;\n', '')], ['plain'], 'no LS range check'),
    ('range', [(DMA_H,
                '    if (!mfc_ea_range_committed(ea, size))\n        return 0;\n',
                '    if (!vm_base)\n        return 0;\n')], ['plain'],
     'no guest range check'),
    ('cache', [(CHANNELS_C,
                '        && mfc_submit_fast(mfc_for(ctx), ctx, v);\n',
                '        && mfc_submit_fast(engine_sticky(ctx), ctx, v);\n'),
               (CHANNELS_C,
                'static inline int spu_mfc_fast_write(spu_context* ctx, uint32_t channel, uint32_t v)\n',
                'static inline mfc_engine* engine_sticky(spu_context* ctx)\n'
                '{\n'
                '    static SPU_THREAD_LOCAL spu_context* s_ctx;\n'
                '    static SPU_THREAD_LOCAL mfc_engine* s_engine;\n'
                '    if (s_ctx != ctx) { s_ctx = ctx; s_engine = mfc_for(ctx); }\n'
                '    return s_engine;\n'
                '}\n\n'
                'static inline int spu_mfc_fast_write(spu_context* ctx, uint32_t channel, uint32_t v)\n')],
     ['plain', 'limit'], 'engine cache without invalidation'),
    ('list', [(DMA_H,
               '    if (cmd != MFC_PUT_CMD && cmd != MFC_GET_CMD)\n        return 0;\n',
               '    if (cmd != MFC_PUT_CMD && cmd != MFC_GET_CMD && cmd != MFC_GETL_CMD)\n'
               '        return 0;\n')], ['plain'], 'list command on the short path'),
    ('repeat', [(DMA_H,
                 '      if (mfc->has_last_command && ea == mfc->last_ea && lsa_in == mfc->last_lsa &&\n',
                 '      if (0 && mfc->has_last_command && ea == mfc->last_ea && lsa_in == mfc->last_lsa &&\n')],
     ['limit'], 'no repeat bound'),
    ('park', [(DMA_H,
               '    if (!(spu->list_stall_mask & (1u << tag)))\n'
               '        mfc->tag_completed |= (1u << tag);\n\n    return 1;\n',
               '    mfc->tag_completed |= (1u << tag);\n\n    return 1;\n')],
     ['plain'], 'parked list tag completes'),
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--base', help='commit or tree without the change (reference build)')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--modes', default='all', help='modes of the fixture (its argument)')
    parser.add_argument('--runs', default=','.join(name for name, _ in RUNS),
                        help='comma list of run names')
    parser.add_argument('--no-mutants', action='store_true')
    args = parser.parse_args()
    runs = [r for r in RUNS if r[0] in args.runs.split(',')]
    if not runs:
        raise Failure('no run selected')
    out = (args.output or ROOT / 'temp/checks' / ('spu-dma-fast-' + str(time.time_ns()))).resolve()
    out.mkdir(parents=True, exist_ok=False)
    report = {'fixture_sha256': sha(ROOT / FIXTURE), 'spu_dma_sha256': sha(ROOT / DMA_H),
              'spu_channels_sha256': sha(ROOT / CHANNELS_C), 'commands': [], 'runs': [],
              'equal': [], 'mutants': []}
    worktrees = []
    failures = []
    builder = None

    def save():
        (out / 'result.json').write_text(json.dumps(report, indent=2))

    def compare(what, first, second):
        if first != second:
            for a, b in zip(first, second):
                if a != b:
                    raise Failure(f'{what}: first differing line\n  {a}\n  {b}')
            raise Failure(f'{what}: outputs differ in length {len(first)} / {len(second)}')
        report['equal'].append(what)
        save()

    save()
    defaults = {}
    try:
        builder = Builder(out, report)
        default = builder.build(ROOT, 'default')
        reference = None
        if args.base:
            if Path(args.base).is_dir():
                base_tree = Path(args.base).resolve()
            else:
                base_tree = Path(tempfile.mkdtemp(prefix='dma-fast-base-'))
                worktrees.append(base_tree)
                subprocess.run(['git', 'worktree', 'add', '--detach', str(base_tree), args.base],
                               cwd=str(ROOT), check=True, capture_output=True, text=True)
            reference = builder.build(base_tree, 'reference', ROOT / FIXTURE)
        for name, options in runs:
            default_lines, default_stdout = run_fixture(default, name, options, out, 'default',
                                                         report, args.modes)
            errors = re.search(r'model-errors=(\d+)', default_stdout)
            if not errors or errors.group(1) != '0':
                shown = [line for line in default_stdout.splitlines() if 'MODEL-ERROR' in line]
                raise Failure(f'{name}: the model of the fixture is wrong:\n'
                              + '\n'.join(shown[:20]))
            defaults[name] = default_lines
            fast_lines = run_fixture(default, name, {SWITCH: '1', **options}, out, 'fast',
                                      report, args.modes)[0]
            if reference:
                reference_lines = run_fixture(reference, name, options, out, 'reference',
                                              report, args.modes)[0]
                compare(f'{name}: reference against default', reference_lines, default_lines)
            compare(f'{name}: default against fast', default_lines, fast_lines)
            print(f'SPU_DMA_FAST oracle: {name} equal '
                  f'({len(default_lines) - 1} cases)', flush=True)
    except Failure as error:
        failures.append(str(error))
    if defaults and not args.no_mutants:
        options_of = dict(runs)
        for label, edits, mutant_runs, what in MUTANTS:
            if any(name not in defaults for name in mutant_runs):
                print(f'mutant {label}: skipped (run not selected)', flush=True)
                continue
            try:
                copy = out / ('mutant-' + label)
                copy.mkdir()
                mutate(ROOT, copy, edits)
                binary = builder.build(copy, 'mutant-' + label)
            except Failure as error:
                failures.append(f'mutant {label} ({what}): build failed\n{error}')
                continue
            caught = []
            for name in mutant_runs:
                try:
                    lines, stdout = run_fixture(binary, name, {SWITCH: '1', **options_of[name]},
                                                out, 'mutant-' + label, report, args.modes)
                except Failure as error:
                    stdout = (out / f'run-mutant-{label}-{name}.stdout').read_text()
                    if 'MODEL-ERROR' not in stdout:
                        caught.append(f'{name}: crashed before a failed case\n{error}')
                        continue
                    caught.append(f'{name}: model error, then ' + (
                        'no exit within 600 s' if 'no exit within' in str(error) else 'a crash'))
                    continue
                base_lines = defaults[name]
                if 'MODEL-ERROR' in stdout:
                    caught.append(f'{name}: model error')
                elif lines != base_lines:
                    caught.append(f'{name}: digest differs from the default run')
                else:
                    caught.append(f'{name}: NOT CAUGHT')
            report['mutants'].append({'label': label, 'what': what, 'result': caught})
            save()
            print(f'mutant {label} ({what}): ' + '; '.join(caught), flush=True)
            if any('NOT CAUGHT' in c or 'crashed before' in c for c in caught):
                failures.append(f'mutant {label}: {caught}')
            shutil.rmtree(copy)
    for tree in worktrees:
        subprocess.run(['git', 'worktree', 'remove', '--force', str(tree)], cwd=str(ROOT),
                       capture_output=True)
        subprocess.run(['git', 'worktree', 'prune'], cwd=str(ROOT), capture_output=True)
    report['failures'] = failures
    save()
    for failure in failures:
        print('FAIL: ' + failure.replace('\n', '\n      '), flush=True)
    print(f'SPU_DMA_FAST oracle: {len(report["equal"])} comparisons equal, '
          f'{len(report["mutants"])} mutants, {len(failures)} failures; {out}', flush=True)
    return 1 if failures else 0



if __name__ == '__main__':
    sys.exit(main())
