#!/usr/bin/env python3
"""Execute the production in-place merge helpers (spu_inplace_merge.h and its
runtime include) in a game-free fixture, and reject source mutants that drop
a guard. The fixture replays the GET / PPU store / SPU change / PUT order of a
job with the production helpers, and checks the DMA call sites. Exit 1 when a
case, a call site or a mutant fails."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SPU = ROOT / 'runtime/spu'
PLATFORM = ROOT / 'runtime/platform'
FIXTURE = ROOT / 'runtime/spu/tests/test_spu_inplace_merge.c'
HEADERS = ('spu_inplace_merge.h', 'spu_inplace_merge_runtime.inc', 'spu_dma.h')
RUNTIME_MUTANTS = ('image-filter-ignored', 'noncanonical-switch-enabled')
DMA_MUTANTS = ('resumed-get-trains',)
# Disabled and invalid settings, each in its own process.
OFF_SETTINGS = ({}, {'SPU_INPLACE_MERGE': '0'}, {'SPU_INPLACE_MERGE': 'true'},
                {'SPU_INPLACE_MERGE': '1', 'SPU_INPLACE_MERGE_IMAGES': '211,'},
                {'SPU_INPLACE_MERGE': '1', 'SPU_INPLACE_MERGE_IMAGES': '211x'},
                {'SPU_INPLACE_MERGE': '1', 'SPU_INPLACE_MERGE_IMAGES': '-1'})

FLAG_AT = '    if (!spu_ipm_context_eligible(spu)) return;\n'
OLD_PATH = ('    if (spu->policy_mode || spu->module_img_a00 || spu->resident_task || spu->resident_ovl ||\n')

# Each removes one guard; the fixture must fail on every one.
MUTANTS = [
    ('copy-every-chunk', 'if (memcmp(ls + o, snap + o, 16)) memcpy(dst + o, ls + o, 16);',
     'memcpy(dst + o, ls + o, 16); if (0) {}'),
    ('changed-chunk-dropped', 'if (memcmp(ls + o, snap + o, 16)) memcpy(dst + o, ls + o, 16);',
     'if (memcmp(ls + o, snap + o, 16)) {}'),
    ('overwritten-record-kept', '        if (r->has && lsa < r->lsa + r->size && r->lsa < lsa + size) {\n            r->has = 0;\n            state->active_mask &= ~(1ULL << i);\n        }',
     '        if (r->has && lsa < r->lsa + r->size && r->lsa < lsa + size) {\n        }'),
    ('address-offset-unchecked', '            ea - r->ea == lsa - r->lsa) {',
     '            1) {'),
    ('snapshot-offset-dropped', '            if (learned && !overlap) return r->snap + offset;',
     '            if (learned && !overlap) return r->snap;'),
    ('image-filter-ignored', '    if (!s_ipm_config.count) return 1;',
     '    return 1;'),
    ('never-learned', '        if (allowed && !learned) spu_ipm_learn(key, image);',
     '        if (0) spu_ipm_learn(key, image);'),
    ('noncanonical-switch-enabled', 's_ipm_config.on = e && strcmp(e, "1") == 0;',
     's_ipm_config.on = e && *e;'),
    ('consumed-bitmap-ignored', '            if (learned && !overlap) return r->snap + offset;',
     '            if (learned) return r->snap + offset;'),
    ('alias-put-keeps-record', '        } else if ((lsa < r->lsa + r->size && r->lsa < lsa + size) ||\n'
     '                   ((uint64_t)ea < (uint64_t)r->ea + r->size &&\n'
     '                    (uint64_t)r->ea < (uint64_t)ea + size)) {\n'
     '            r->has = 0;\n'
     '            state->active_mask &= ~(1ULL << idx);\n'
     '        }',
     '        } else if ((lsa < r->lsa + r->size && r->lsa < lsa + size) ||\n'
     '                   ((uint64_t)ea < (uint64_t)r->ea + r->size &&\n'
     '                    (uint64_t)r->ea < (uint64_t)ea + size)) {\n'
     '        }'),
    ('exposed-context-merges', '    if (!spu_ipm_on() || spu->ls != spu->ls_store ||\n'
     '        __atomic_load_n(&spu->ipm_ls_exposed, __ATOMIC_ACQUIRE)) return NULL;',
     '    if (!spu_ipm_on() || spu->ls != spu->ls_store) return NULL;'),
    ('exposed-at-get-ignored', '    if (!spu_ipm_on() || spu->ls != spu->ls_store || size < 16 || size > 0x10000u ||\n'
     '        __atomic_load_n(&spu->ipm_ls_exposed, __ATOMIC_ACQUIRE)) return;',
     '    if (!spu_ipm_on() || spu->ls != spu->ls_store || size < 16 || size > 0x10000u) return;'),
    ('mode-0-merges', '    int image = allow_merge ? spu_ipm_issuing_image(spu) : -1;\n'
     '    int allowed = allow_merge && spu_ipm_image_allowed(image);',
     '    int image = spu_ipm_issuing_image(spu);\n'
     '    int allowed = spu_ipm_image_allowed(image);'),
    ('no-span-issuer-merges', '    if (spu->resident_task || spu->resident_ovl || spu->image_id == 0) return -1;',
     '    if (0) return -1;'),
    ('invalidate-removed', '    spu_ipm_invalidate(spu, lsa, size);\n    if (!spu_ipm_on() || spu->ls != spu->ls_store || size < 16',
     '    if (!spu_ipm_on() || spu->ls != spu->ls_store || size < 16'),
    ('resumed-get-trains', '            if (allow_merge)\n'
     '                spu_ipm_note_get',
     '            if (1)\n'
     '                spu_ipm_note_get'),
    # The flag of a context: one guard per entry point, one term per case.
    ('flag-at-get-ignored',
     FLAG_AT + '    spu_ipm_invalidate(spu, lsa, size);',
     '    spu_ipm_invalidate(spu, lsa, size);'),
    ('flag-at-put-ignored',
     '        __atomic_load_n(&spu->ipm_ls_exposed, __ATOMIC_ACQUIRE)) return NULL;\n'
     '    if (!spu_ipm_context_eligible(spu)) return NULL;',
     '        __atomic_load_n(&spu->ipm_ls_exposed, __ATOMIC_ACQUIRE)) return NULL;'),
    ('flag-at-invalidate-ignored',
     FLAG_AT + '    spu_ipm_state* state = spu_ipm_for(spu);\n'
     '    uint64_t mask = state->active_mask;\n'
     '    while (mask) {\n'
     '        uint32_t i = spu_ipm_ctz64(mask);\n'
     '        mask &= mask - 1u;\n'
     '        spu_ipm_record* r = &state->records[i];\n'
     '        if (r->has && lsa < r->lsa + r->size && r->lsa < lsa + size) {',
     '    spu_ipm_state* state = spu_ipm_for(spu);\n'
     '    uint64_t mask = state->active_mask;\n'
     '    while (mask) {\n'
     '        uint32_t i = spu_ipm_ctz64(mask);\n'
     '        mask &= mask - 1u;\n'
     '        spu_ipm_record* r = &state->records[i];\n'
     '        if (r->has && lsa < r->lsa + r->size && r->lsa < lsa + size) {'),
    ('flag-at-invalidate-ea-ignored',
     FLAG_AT + '    spu_ipm_state* state = spu_ipm_for(spu);\n'
     '    uint64_t mask = state->active_mask;\n'
     '    while (mask) {\n'
     '        uint32_t i = spu_ipm_ctz64(mask);\n'
     '        mask &= mask - 1u;\n'
     '        spu_ipm_record* r = &state->records[i];\n'
     '        if (r->has && (uint64_t)ea < (uint64_t)r->ea + r->size &&',
     '    spu_ipm_state* state = spu_ipm_for(spu);\n'
     '    uint64_t mask = state->active_mask;\n'
     '    while (mask) {\n'
     '        uint32_t i = spu_ipm_ctz64(mask);\n'
     '        mask &= mask - 1u;\n'
     '        spu_ipm_record* r = &state->records[i];\n'
     '        if (r->has && (uint64_t)ea < (uint64_t)r->ea + r->size &&'),
    ('flag-read-once', '    if (spu->ipm_image != spu->image_id) {',
     '    if (!spu->ipm_image) {'),
    ('policy-context-flagged', OLD_PATH,
     '    if (spu->module_img_a00 || spu->resident_task || spu->resident_ovl ||\n'),
    ('module-context-flagged', OLD_PATH,
     '    if (spu->policy_mode || spu->resident_task || spu->resident_ovl ||\n'),
    ('task-context-flagged', OLD_PATH,
     '    if (spu->policy_mode || spu->module_img_a00 || spu->resident_ovl ||\n'),
    ('overlay-context-flagged', OLD_PATH,
     '    if (spu->policy_mode || spu->module_img_a00 || spu->resident_task ||\n'),
    ('image-zero-context-flagged', '        spu->image_id == 0)\n        return 1;',
     '        0)\n        return 1;'),
    ('span-context-flagged', '        if (spu->resident_code[r].image_id) return 1;',
     '        if (0) return 1;'),
    ('active-mask-not-set', '    state->active_mask |= (1ULL << idx);',
     '    (void)idx;'),
    ('active-mask-wrong-order',
     '        uint32_t k = spu_ipm_clz64(rot);\n'
     '        rot &= ~(1ULL << (63u - k));\n'
     '        uint32_t idx = (newest - k) & (SPU_IPM_RING - 1u);',
     '        uint32_t idx = spu_ipm_ctz64(rot);\n'
     '        rot &= rot - 1u;'),
    ('ea-invalidate-kept',
     '        if (r->has && (uint64_t)ea < (uint64_t)r->ea + r->size &&\n'
     '            (uint64_t)r->ea < (uint64_t)ea + size) {\n'
     '            r->has = 0;\n'
     '            state->active_mask &= ~(1ULL << i);\n'
     '        }',
     '        if (r->has && (uint64_t)ea < (uint64_t)r->ea + r->size &&\n'
     '            (uint64_t)r->ea < (uint64_t)ea + size) {\n'
     '        }'),
]


def require(cond, what):
    if not cond:
        raise SystemExit('FAIL source: ' + what)


def source_checks(spu, inc, ctx, reg, chan, dma):
    require(dma.count('            if (allow_merge)\n'
                      '                spu_ipm_note_get(spu, lsa, (uint32_t)ea, size, ls_ptr);') == 1,
            'only an initial GET can establish a merge baseline')
    require(dma.count('spu_ipm_put_snap_mode(spu, lsa, (uint32_t)ea, size, allow_merge)') == 1,
            'the PUT path selects the snapshot once, only with the switch, with allow_merge')
    # SPU_DMA_FAST adds a second PUT body (mfc_submit_fast). A plain PUT merges
    # there too, so each of the two PUT bodies must hold both copies.
    COPY = 'spu_ipm_copy(ea_ptr, ls_ptr, size, ipm_snap);'
    require(dma.count(COPY) == 4,
            'every PUT body copies through spu_ipm_copy twice '
            '(reserved-line and plain), on the ordinary and the fast path')
    slow, fast = dma[:dma.index('static inline int mfc_submit_fast')], \
        dma[dma.index('static inline int mfc_submit_fast'):]
    for where, part in (('ordinary', slow), ('fast', fast)):
        require(part.count(COPY) == 2,
                'the ' + where + ' PUT path copies through spu_ipm_copy for the '
                'reserved-line and the plain span')
        require('memcpy(ea_ptr, ls_ptr, size);' not in part,
                'no ' + where + ' PUT copy bypasses the merge')
    require('spu_ipm_put_snap_mode(spu, lsa, ea32, size, 1)' in fast,
            'the fast PUT path selects the snapshot with merge allowed, as a plain PUT may')
    require(spu.count('#define SPU_IPM_RING 64u') == 1, 'ring size is defined once')
    require('ipm_ls_exposed' in ctx, 'context holds ipm_ls_exposed')
    require(ctx.count('int ipm_image;\n    int ipm_image_ok;') == 1,
            'context holds the image of the flag and the flag')
    require('spu_ipm_state ipm;' in dma, 'the MFC engine owns the merge state')
    require(dma.count('spu_ipm_release(&mfc->ipm);') == 1, 'engine destruction releases the snapshots')
    require('mfc_engine_destroy(' in reg, 'registry teardown destroys private engine state')
    require(chan.count('(void)spu_ipm_put_snap_mode(ctx, lsa, ea, MFC_ATOMIC_LINE, 0)') == 2,
            'both atomic commit paths consume merge eligibility (PUTLLC and PUTLLUC/PUTQLLUC)')
    require('if (cmd == MFC_GETLLAR_CMD) spu_ipm_invalidate(ctx, lsa, MFC_ATOMIC_LINE);' in chan,
            'GETLLAR invalidates the line')
    require(chan.index('spu_ipm_state* spu_ipm_for(spu_context* spu)') < chan.index('#include "spu_inplace_merge_runtime.inc"'),
            'the channel runtime defines spu_ipm_for before the runtime include')
    require('long long g_spu_ipm_stat[4];' in inc,
            'spu_inplace_merge_runtime.inc defines the merge counters')
    require('#define SPU_IPM_KEYS 4096u' in spu, 'key table size matches its definition')
    require(spu.count(FLAG_AT) == 3,
            'invalidate, invalidate_ea and note_get test the flag first')
    require(spu.count('    if (!spu_ipm_context_eligible(spu)) return NULL;') == 1,
            'put_snap_mode tests the flag first')
    for name, first in (('spu_ipm_invalidate(', 'if (r->has && lsa < r->lsa + r->size'),
                        ('spu_ipm_invalidate_ea(', 'if (r->has && (uint64_t)ea < (uint64_t)r->ea'),
                        ('spu_ipm_note_get(', 'spu_ipm_invalidate(spu, lsa, size);')):
        at = spu.index('static inline void ' + name)
        require(FLAG_AT in spu[at:spu.index(first, at)],
                name + ' returns before its first record loop when the flag is clear')


def run(args, env=None, timeout=60):
    """A run that does not end in time is a failure with the reason 'timeout'."""
    try:
        return subprocess.run(args, capture_output=True, text=True, timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(args, 124, '', 'FAIL timeout after %d s\n' % timeout)


def build_run(root, name, mutation, cc):
    d = root / name
    d.mkdir()
    # Copy the header chain that reaches spu_inplace_merge.h, so a mutated
    # helper shadows the tree while spu_context.h keeps its ../../include path.
    for header in HEADERS:
        (d / header).write_bytes((SPU / header).read_bytes())
    if mutation is not None:
        old, new = mutation
        target = d / ('spu_inplace_merge_runtime.inc' if name in RUNTIME_MUTANTS
                      else 'spu_dma.h' if name in DMA_MUTANTS else 'spu_inplace_merge.h')
        target.write_text(target.read_text(encoding='utf-8').replace('\r\n', '\n')
                          .replace(old, new, 1), encoding='utf-8')
    src, exe = d / 'check.c', d / ('check.exe' if os.name == 'nt' else 'check')
    src.write_text(FIXTURE.read_text(encoding='utf-8').replace(
        '@IPM_INCLUDES@', '#include "spu_inplace_merge_runtime.inc"'), encoding='utf-8')
    cmd = [cc, '-std=gnu17', '-O2', '-UNDEBUG',
           '-I' + str(d), '-I' + str(ROOT / 'include'), '-I' + str(SPU), '-I' + str(PLATFORM),
           str(src), str(PLATFORM / 'win32_compat.c'), '-o', str(exe)]
    if os.name != 'nt':
        cmd.insert(1, '-pthread')
    build = run(cmd, timeout=180)
    if build.returncode:
        return False, 'build failed: ' + (build.stderr + build.stdout)[-1500:]
    clean = {k: v for k, v in os.environ.items() if not k.startswith('SPU_')}
    runs = [run([str(exe)], env=clean)]
    # Each child publishes its configuration once, so each setting needs its
    # own process.
    for selection in OFF_SETTINGS:
        runs.append(run([str(exe), '--off'], env={**clean, **selection}))
    text = '\n'.join(r.stdout + r.stderr for r in runs)
    return all(r.returncode == 0 for r in runs), text


def main():
    cc = shutil.which(os.environ.get('CC', 'clang'))
    if not cc:
        raise SystemExit('FAIL: no C compiler')
    read = lambda p: p.read_text(encoding='utf-8').replace('\r\n', '\n')
    spu, inc, ctx, reg, chan, dma = (read(SPU / n) for n in
                                     ('spu_inplace_merge.h', 'spu_inplace_merge_runtime.inc',
                                      'spu_context.h', 'spu_mfc_registry.h', 'spu_channels.c', 'spu_dma.h'))
    source_checks(spu, inc, ctx, reg, chan, dma)
    print('PASS source: call sites, context fields and flag guards')
    ok = True
    with tempfile.TemporaryDirectory() as tmp:
        passed, text = build_run(Path(tmp), 'current', None, cc)
        ok = passed
        print(('PASS' if passed else 'FAIL') + ' current: ' +
              (' '.join(text.split()[-12:]) if passed else
               '\n'.join(l for l in text.splitlines() if l.startswith('FAIL'))[-1500:] or text[-1500:]))
        for name, old, new in MUTANTS:
            source = (inc if name in RUNTIME_MUTANTS else dma if name in DMA_MUTANTS else spu)
            if source.count(old) != 1:
                print(f'FAIL mutant {name}: anchor found {source.count(old)} times')
                ok = False
                continue
            passed, text = build_run(Path(tmp), name, (old, new), cc)
            fails = [l for l in text.splitlines() if l.startswith('FAIL')]
            print(f"{'mutant' if not passed else 'FAIL mutant'} {name} "
                  f"{'caught' if not passed else 'NOT caught'}: {fails[:2]}")
            ok = ok and not passed
    if not ok:
        raise SystemExit(1)
    print('PASS: SPU in-place merge contract and', len(MUTANTS), 'mutants rejected')


if __name__ == '__main__':
    main()
