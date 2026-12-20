#!/usr/bin/env python3
"""`spu_lifter.py --local-branches`: one guest program lifted as drain hops and
as local gotos.

  1. the oracle proves that both lifts carry each guest instruction with the
     same text, and that each cross-chunk transfer still reaches its guest PC;
  2. the oracle rejects a changed statement, a retargeted goto and a missing
     instruction;
  3. --max-group-insns and --keep-hops keep their transfers on the drain loop;
  4. thirty random control-flow graphs pass the oracle with a random cap and
     a random kept guest PC, and no local transfer goes back;
  5. --plain-chunks keeps the listed chunk plain: its function text equals
     the drain-hop lift, the transfers into it and out of it stay hops, and a
     listed PC that is not a chunk start stops the lifter;
  6. all lifts reach the state the interpreter reaches (needs a C compiler).

--static-only runs the steps 1 to 5 and prints one SKIP line for the step 6.
A checkout without runtime/spu/tests can run the test that way.
"""
import argparse
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from spu_disasm import spu_decode                 # noqa: E402
from spu_lifter import SPULifter                  # noqa: E402
import spu_local_branches_oracle as oracle        # noqa: E402
from wrap_spu_elf import wrap                     # noqa: E402

LIFTER = ROOT / 'tools/spu_lifter.py'
ORACLE = ROOT / 'tools/spu_local_branches_oracle.py'
ENTRY, STOP_PC = 0x1000, 0x8000
BRANCHES = ('br', 'brz', 'brnz', 'brsl')

# The loop calls `leaf` and counts r4 down to 0. `loop` leaves three ways:
# two branches and a fall-through. `br loop` is the one backward transfer,
# and `bi r6` the one indirect transfer: both must stay drain hops. `leaf` is
# called from inside a region and is a region member itself.
PROGRAM = '''
entry:  il   r3, 0
        il   r4, 3
loop:   brz  r4, done
        brnz r3, body
        il   r7, 0x2000
body:   stqd r0, -16(r7)
        brsl r0, leaf
        a    r3, r3, r5
        lqd  r0, -16(r7)
        ai   r4, r4, -1
        br   loop
        stop
done:   ila  r6, tail
        br   save
        stop
save:   stqd r3, 0(r7)
        bi   r6
        stop
leaf:   il   r5, 10
        brnz r4, leaf2
        il   r5, 0
leaf2:  a    r5, r5, r4
        bi   r0
        stop
        stop
tail:   lqd  r9, 0(r7)
        ai   r9, r9, 1
        stqd r9, 0(r7)
        bi   r0
'''


def record(name):
    print('PASS ' + name, flush=True)


def run(argv, **kw):
    argv = [str(a) for a in argv]
    result = subprocess.run(argv, capture_output=True, text=True, timeout=600, **kw)
    assert result.returncode == 0, '%s failed with %d:\n%s\n%s' % (
        argv[0], result.returncode, result.stdout[-4000:], result.stderr[-4000:])
    return result.stdout


def ri16(op, imm, rt):
    return (op << 23) | ((imm & 0xFFFF) << 7) | rt


def ri10(op, imm, ra, rt):
    return (op << 24) | ((imm & 0x3FF) << 14) | (ra << 7) | rt


def rr(op, rb, ra, rt):
    return (op << 21) | (rb << 14) | (ra << 7) | rt


def assemble(text, base):
    """Assemble the fixture. A line is `[label:] mnemonic operands`. `rN` is a
    register, a branch names a label, a load or store takes `d(rN)` with d in
    bytes. Returns (words, labels). The decoder and the lifter's branch target
    reader must see each word as the line states it."""
    rows, labels = [], {}
    for line in text.strip().splitlines():
        m = re.match(r'(\w+):\s*(.*)$', line.strip())
        if m:
            labels[m.group(1)] = base + 4 * len(rows)
            line = m.group(2)
        if line:
            rows.append(line.split(None, 1))
    reg = lambda n: int(n[1:])      # noqa: E731
    words = []
    for i, row in enumerate(rows):
        op = row[0]
        args = [a.strip() for a in row[1].split(',')] if len(row) > 1 else []
        addr = base + 4 * i
        value = lambda a: int(a, 0) if a[0] in '-0123456789' else labels[a]   # noqa: E731
        if op in ('il', 'ila'):
            word = ri16(0x81 if op == 'il' else 0x84, value(args[1]), reg(args[0]))
        elif op == 'ai':
            word = ri10(0x1C, int(args[2], 0), reg(args[1]), reg(args[0]))
        elif op == 'a':
            word = rr(0x0C0, reg(args[2]), reg(args[1]), reg(args[0]))
        elif op == 'nop':
            word = 0x40200000
        elif op in ('stqd', 'lqd'):
            m = re.match(r'(-?\w+)\((r\d+)\)$', args[1])
            assert m, row
            d, ra = m.groups()
            word = ri10(0x24 if op == 'stqd' else 0x34, int(d, 0) >> 2, reg(ra), reg(args[0]))
        elif op == 'bi':
            word = rr(0x1A8, 0, reg(args[0]), 0)
        elif op == 'stop':
            word = 0
        else:
            word = ri16({'br': 0x64, 'brz': 0x40, 'brnz': 0x42, 'brsl': 0x66}[op],
                        (labels[args[-1]] - addr) >> 2, 0 if op == 'br' else reg(args[0]))
        insn = spu_decode(word, addr)
        assert insn.mnemonic == op, (row, insn.mnemonic)
        if op in BRANCHES:
            assert SPULifter._branch_target(insn) == labels[args[-1]], row
        elif args and args[-1] in labels:
            assert '0x%X' % labels[args[-1]] in insn.operands, row
        words.append(word)
    return words, labels


def lift(out, name, *extra):
    """Lift the fixture with the symbol prefix `name_` into out/name."""
    folder = out / name
    run([sys.executable, LIFTER, '--auto-functions', out / 'program.elf',
         '-o', folder, '--symbol-prefix', name + '_', *extra])
    return folder


def with_base_prefix(folder, out):
    """A copy of one lift with the symbol prefix of the base lift. The oracle
    compares two lifts of one unit, and those always share their prefix."""
    copy = out / ('prefix_' + folder.name)
    copy.mkdir()
    for name in ('spu_recomp.c', 'spu_recomp.h'):
        text = (folder / name).read_text()
        assert folder.name + '_' in text
        (copy / name).write_text(text.replace(folder.name + '_', 'lbase_'))
    return copy


def function_text(folder, prefix, pc):
    """The lines of one chunk function of one lift, from its header to its
    closing brace. The entry functions of a region member hold one call."""
    lines = (folder / 'spu_recomp.c').read_text().split('\n')
    header = 'void %s_spu_func_%08X(spu_context* ctx) {' % (prefix, pc)
    start = lines.index(header)
    return lines[start:lines.index('}', start) + 1]


def verdict(base, new):
    """Exit status of the oracle CLI for two lifted files."""
    result = subprocess.run([sys.executable, str(ORACLE), str(base / 'spu_recomp.c'),
                             str(new / 'spu_recomp.c'),
                             '--header', str(base / 'spu_recomp.h'), str(new / 'spu_recomp.h')],
                            capture_output=True, text=True)
    return result.returncode, result.stdout


def random_program(rng):
    """A random control-flow graph in the fixture text format. Each block
    holds register operations and ends in a branch, a call, a return, a stop
    or nothing (it runs into the next block)."""
    names = ['b%d' % i for i in range(rng.randint(4, 12))]
    lines = []
    for name in names:
        lines.append(name + ':')
        for _ in range(rng.randint(1, 4)):
            lines.append(rng.choice([
                'il r%d, %d' % (rng.randint(3, 10), rng.randint(-8, 8)),
                'ai r%d, r%d, %d' % (rng.randint(3, 10), rng.randint(3, 10), rng.randint(-8, 8)),
                'a r%d, r%d, r%d' % tuple(rng.randint(3, 10) for _ in range(3)),
                'nop']))
        end = rng.randint(0, 9)
        if end < 3:
            lines.append('%s r%d, %s' % (rng.choice(('brz', 'brnz')), rng.randint(3, 10),
                                        rng.choice(names)))
        elif end == 3:
            lines.append('br ' + rng.choice(names))
        elif end == 4:
            lines.append('brsl r0, ' + rng.choice(names))
        elif end == 5:
            lines.append('bi r0')
        elif end == 6:
            lines.append('stop')
    return '\n'.join(lines)


def execute(out, folders, words, titles=('drain-hop lift', 'local-branches lift',
                                         'plain-chunk lift')):
    """Compile both lifts with the runtime and run them against the interpreter.
    A missing compiler skips the step, except under CI=1."""
    compiler = ((os.environ.get('MV_CLANG') or shutil.which('clang-cl')) if os.name == 'nt'
                else (os.environ.get('CC') or shutil.which('cc')))
    if not compiler:
        if os.environ.get('CI'):
            raise SystemExit('FAIL: no C compiler for the execution check')
        print('SKIP: no C compiler for the execution check; the static checks passed')
        return
    entry = '%08X' % ENTRY
    header = ['#define ENTRY 0x%Xu' % ENTRY, '#define STOP_PC 0x%Xu' % STOP_PC,
              '#define PROGRAM_WORDS %du' % len(words), '#define VARIANTS %d' % len(folders),
              'static const uint32_t program[PROGRAM_WORDS] = {'
              + ','.join('0x%08Xu' % w for w in words) + '};']
    for name in folders:
        header.append('void %s_spu_func_%s(spu_context*);' % (name, entry))
        header.append('void %s_spu_recomp_register(void);' % name)
    header.append('static void (*const entries[VARIANTS])(spu_context*) = {'
                  + ','.join('%s_spu_func_%s' % (n, entry) for n in folders) + '};')
    header.append('static void (*const registrations[VARIANTS])(void) = {'
                  + ','.join('%s_spu_recomp_register' % n for n in folders) + '};')
    assert len(titles) >= len(folders)
    header.append('static const char* const names[VARIANTS] = {'
                  + ','.join('"%s"' % title for title in titles[:len(folders)]) + '};')
    (out / 'local_branches_programs.h').write_text('\n'.join(header) + '\n')

    spu = ROOT / 'runtime/spu'
    runtime = ['spu_channels.c', 'spu_drain.c', 'spu_lockstep.c', 'spu_coherency.c',
               'spu_workload.c', 'spurs_policy.c', 'spurs_job.c', 'spu_tsp_weak.c',
               'spu_vm_pagemap.c', 'spurs_policy_blob_weak.c', 'spu_interp.c',
               'spu_float_simd.c', 'spu_task_lifecycle.c']
    driver = spu / 'tests/test_spu_local_branches.c'
    runtime = [spu / n for n in runtime] + [ROOT / 'runtime/platform/win32_compat.c',
                                            ROOT / 'runtime/memory/guest_read_sync.c']
    includes = [out, *folders.values(), ROOT / 'include', spu, ROOT / 'runtime/platform']
    binary = out / ('test.exe' if os.name == 'nt' else 'test')
    # Both lifts are named spu_recomp.c, so each one gets its own object file.
    if os.name == 'nt':
        flags = [compiler, '/nologo', '/TC', '/std:c17', '/O1', '/UNDEBUG', '/MDd',
                 *['/I' + str(p) for p in includes]]
        for name, folder in folders.items():
            run([*flags, '/c', folder / 'spu_recomp.c', '/Fo' + str(out / (name + '.obj'))])
        argv = [*flags, driver, *runtime, *[out / (n + '.obj') for n in folders],
                '/Fo' + str(out) + os.sep, '/Fe' + str(binary), '/link', 'Synchronization.lib']
    else:
        flags = [compiler, '-std=gnu17', '-O1', '-UNDEBUG', *['-I' + str(p) for p in includes]]
        for name, folder in folders.items():
            run([*flags, '-c', folder / 'spu_recomp.c', '-o', out / (name + '.o')])
        argv = [*flags, driver, *runtime, *[out / (n + '.o') for n in folders],
                '-pthread', '-lm', '-o', binary]
    run(argv)
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_'))}
    stdout = run([binary], env=env, cwd=out)
    final = 'PASS %d lifts of one guest program reach the interpreter state: drain hops and local gotos' % len(folders)
    assert final in stdout, stdout
    record('%d lifts reach the interpreter state (GPR, local store, PC, status)' % len(folders))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--keep', action='store_true', help='keep the output directory')
    ap.add_argument('--static-only', action='store_true',
                    help='do not compile and run the lifts (step 6)')
    args = ap.parse_args()
    out = Path(tempfile.mkdtemp(prefix='spu-local-branches-')).resolve()
    try:
        words, labels = assemble(PROGRAM, ENTRY)
        image = out / 'program.elf'
        image.write_bytes(wrap(struct.pack('>' + 'I' * len(words), *words),
                               base=ENTRY, entry=ENTRY))
        base = lift(out, 'lbase')
        local = lift(out, 'lbnew', '--local-branches')
        cap = lift(out, 'lbcap', '--local-branches', '--max-group-insns', '10')
        keep = lift(out, 'lbkeep', '--local-branches', '--keep-hops', '0x%X' % labels['done'])

        # 1. The oracle passes on each lift.
        for folder in (local, cap, keep):
            code, text = verdict(base, with_base_prefix(folder, out))
            assert code == 0, text
        record('oracle: same guest PCs, same statement text, each transfer on its guest PC (3 lifts)')
        sites = {n: oracle.site_counts(oracle.parse(f / 'spu_recomp.c'))
                 for n, f in (('base', base), ('local', local), ('cap', cap), ('keep', keep))}
        assert sites['base']['drain_sites'] == 9 and sites['base']['local_sites'] == 0, sites['base']
        new = sites['local']
        assert (new['drain_sites'], new['local_sites'], new['regions']) == (2, 7, 2), new
        assert new['hop_backward'] == 1 and new['local_backward'] == 0, new
        assert new['chunks_reached_from_local_cycle'] == 0, new
        # Entry, loop and body form the longest run of guest instructions
        # between two drain hops: 2 + 3 + 6.
        assert new['insns_between_drains'] == 11, new
        record('site counts: 7 forward transfers are local; the backward and the indirect transfer stay hops')

        # 2. The oracle rejects seven defects.
        text = (out / 'prefix_lbnew' / 'spu_recomp.c').read_text()
        gone = 'ctx->pc = 0x%X; goto loc_%08X;' % (labels['done'], labels['done'])
        elsewhere = 'ctx->pc = 0x%X; goto loc_%08X;' % (labels['save'], labels['save'])
        mutants = [
            ('changed statement',
             lambda t: t.replace('ctx->gpr[3] = spu_il(0);', 'ctx->gpr[3] = spu_il(1);', 1)),
            ('goto to another guest PC', lambda t: t.replace(gone, elsewhere, 1)),
            ('missing instruction',
             lambda t: re.sub(r'[^\n]*ctx->gpr\[4\] = spu_il\(3\);\n', '', t, count=1)),
            ('dropped branch condition',
             lambda t: t.replace('if (ctx->gpr[4]._u32[0] == 0) { ctx->pc = 0x%X; goto loc_%08X; }'
                                 % (labels['done'], labels['done']), gone, 1)),
            ('entry switch that skips a chunk',
             lambda t: t.replace('case 3: goto loc_%08X;' % labels['done'],
                                 'case 3: goto loc_%08X;' % labels['save'], 1)),
            ('thunk with a wrong entry',
             lambda t: t.replace('lbase_spu_region_%08X(ctx, 3);' % ENTRY,
                                 'lbase_spu_region_%08X(ctx, 4);' % ENTRY, 1)),
            ('table entry with a wrong function',
             lambda t: t.replace('0x%08Xu, lbase_spu_func_%08X,' % (labels['done'], labels['done']),
                                 '0x%08Xu, lbase_spu_func_%08X,' % (labels['done'], labels['save']), 1)),
        ]
        mutant = out / 'mutant'
        mutant.mkdir()
        shutil.copy(base / 'spu_recomp.h', mutant / 'spu_recomp.h')
        for name, mutate in mutants:
            changed = mutate(text)
            assert changed != text, name
            (mutant / 'spu_recomp.c').write_text(changed)
            code, report = verdict(base, mutant)
            assert code != 0, name + ': the oracle did not reject the mutant\n' + report
            record('oracle rejects the ' + name)

        # 3. The instruction cap and the host entry list keep hops.
        # The cap of 10 instructions keeps `body` out of the region (5 + 6 > 10),
        # so both ways into `body` stay hops. The first region holds the other
        # four chunks and reaches the cap. `leaf` and `leaf2` form the second.
        assert (sites['cap']['regions'], sites['cap']['max_region_insns'],
                sites['cap']['local_sites'], sites['cap']['drain_sites']) == (2, 10, 5, 4), sites['cap']
        # With `done` kept as a hop, `loop` -> `done` is a trampoline and
        # `done` starts its own region with `save`. The hops left are that
        # branch, the `br loop` and the `bi r6`.
        assert (sites['keep']['regions'], sites['keep']['local_sites'],
                sites['keep']['drain_sites']) == (3, 6, 3), sites['keep']
        kept = oracle.parse(keep / 'spu_recomp.c')
        assert kept.pc_index[labels['loop']].kind == 'ctramp'         # brz r4, done
        assert kept.pc_index[labels['loop'] + 4].kind == 'clgoto'     # brnz r3, body
        record('--max-group-insns caps the region; --keep-hops keeps the branch to the listed guest PC')

        # 3b. A plain chunk. `leaf` is a region member without the option: its
        # branch to `leaf2` and its fall-through into `leaf2` are local, and
        # the call from `body` goes to its entry function. With `leaf` listed,
        # both transfers stay hops and the function has the text of the base
        # lift, so a host binding that wraps the entry function sees each way in.
        plain = lift(out, 'lbplain', '--local-branches', '--plain-chunks', '0x%X' % labels['leaf'])
        code, text = verdict(base, with_base_prefix(plain, out))
        assert code == 0, text
        sites['plain'] = oracle.site_counts(oracle.parse(plain / 'spu_recomp.c'))
        assert (sites['plain']['local_sites'], sites['plain']['drain_sites']) == (5, 4), sites['plain']
        renamed = out / 'prefix_lbplain'
        assert function_text(renamed, 'lbase', labels['leaf']) == function_text(base, 'lbase', labels['leaf'])
        assert function_text(renamed, 'lbase', labels['save']) != function_text(base, 'lbase', labels['save'])
        text = (renamed / 'spu_recomp.c').read_text()
        assert 'loc_%08X' % labels['leaf'] not in text                  # no label, no goto
        assert '{ ctx->pc = 0x%X; }' % labels['leaf'] not in text       # no fall-through tail
        # The call from `body` reaches the entry function, as in the base lift.
        assert text.count('lbase_spu_func_%08X(ctx)' % labels['leaf']) == 1
        assert text.count('lbase_spu_func_%08X;' % labels['leaf2']) == 2  # the branch and the tail of `leaf` hop
        record('--plain-chunks: the listed chunk keeps the text of the drain-hop lift; '
               'no goto or fall-through leads into it')
        # A listed PC that is not a chunk start stops the lifter.
        result = subprocess.run([sys.executable, str(LIFTER), '--auto-functions', str(out / 'program.elf'),
                                 '-o', str(out / 'lbbad'), '--symbol-prefix', 'lbbad_',
                                 '--local-branches', '--plain-chunks', '0x%X' % (labels['leaf'] + 4)],
                                capture_output=True, text=True)
        assert result.returncode != 0 and 'not chunk starts' in result.stderr, result.stderr[-2000:]
        record('--plain-chunks rejects a PC that is not a chunk start')

        # 4. Random control-flow graphs. Each one is lifted without the
        # option and with it, a random cap and a random kept guest PC.
        rng = random.Random(7)
        formed = localized = 0

        for k in range(30):
            text = random_program(rng)
            random_words, random_labels = assemble(text, ENTRY)
            image = out / ('random%d.elf' % k)
            image.write_bytes(wrap(struct.pack('>' + 'I' * len(random_words), *random_words),
                                   base=ENTRY, entry=ENTRY))
            kept = rng.choice(sorted(random_labels.values()))
            folders = []
            for extra in ([], ['--local-branches', '--max-group-insns', str(rng.choice((12, 40, 4000))),
                               '--keep-hops', '0x%X' % kept]):
                folder = out / ('random%d%s' % (k, 'new' if extra else 'base'))
                run([sys.executable, LIFTER, '--auto-functions', image, '-o', folder,
                     '--symbol-prefix', 'p_', *extra])
                folders.append(folder)
            old, fresh = [oracle.parse(str(f / 'spu_recomp.c')) for f in folders]
            problems, _, _ = oracle.compare(old, fresh, [str(f / 'spu_recomp.h') for f in folders])
            assert not problems, 'random program %d:\n%s\n%s' % (k, text, '\n'.join(problems))
            before, after = oracle.site_counts(old), oracle.site_counts(fresh)
            assert after['local_backward'] == 0, text
            assert after['drain_sites'] == before['drain_sites'] - after['local_sites'], text
            formed += after['regions'] > 0
            localized += after['local_sites']
        # The step is void without regions and local transfers.
        assert formed >= 10 and localized >= 20, (formed, localized)
        record('oracle: 30 random control-flow graphs pass; %d form regions, %d transfers are local; '
               'no local transfer goes back' % (formed, localized))

        # 6. All lifts run.
        if args.static_only:
            print('SKIP: --static-only: no lift was compiled or run', flush=True)
        else:
            execute(out, {'lbase': base, 'lbnew': local, 'lbplain': plain}, words)
    except AssertionError:
        print('Output kept for diagnosis: ' + str(out), file=sys.stderr)
        raise
    if args.keep:
        print('Output kept: ' + str(out))
    else:
        shutil.rmtree(out, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
