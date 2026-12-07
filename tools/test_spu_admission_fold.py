#!/usr/bin/env python3
"""Admission word of the SPU admission checks: one decision for the switches that
have one value for a job.

1. Audits the production sources: spu_native_owned_run_ok and the two hop hooks
   read no switch on a call. The stop list, spu_task_launch_check and
   spu_check_stack_reset keep their tests of the context state on each call. Each
   launch option is read from the environment one time. The list of
   SPU_LAUNCH_QUIET_IMAGES also.
2. Compiles runtime/spu/tests/test_spu_admission_fold.c with the production
   headers, the production option readers and spu_task_launch_check of spu_drain.c
   and the production ls_arm_now. For on, off and mixed switches the fixture holds:
   - spu_native_owned_run_ok gives the result of the retained per-call test
     (!spu_native_owned_stop_reason) on each state of the context;
   - a hop hook (spu_hop_lockstep, spu_hop_launch) has the effect of the call
     that it replaces, and makes no call when the word permits the skip;
   - the word holds no switch that the runtime did not read.
   - a job image of SPU_LAUNCH_QUIET_IMAGES skips the LS-0 job end of the launch
     check while no trace option is on and no entry is registered. No other image
     does. A value outside 0 to 255 stops the process.
3. Builds one mutant of the production text per rule (--production-only skips
   them). A mutant is rejected when the audit names it or when the fixture fails:
   a switch read on each call, a folded check that ignores one switch, a check of
   mutable state that the word holds in its place, a word taken before a switch
   was read, a publication that does not take the word again.
No game input; no performance claim."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
GATE = 'runtime/spu/spu_native_owned.h'
HOP = 'runtime/spu/spu_context.h'
DRAIN = 'runtime/spu/spu_drain.c'
LOCK = 'runtime/spu/spu_lockstep.c'
CHANNELS = 'runtime/spu/spu_channels.c'
FILES = [GATE, HOP, DRAIN, LOCK, CHANNELS]
FIXTURE = ROOT / 'runtime/spu/tests/test_spu_admission_fold.c'
# mode -> (argument of the fixture, environment of the run, text of a stop). A mode
# with a text must stop with a nonzero exit code and print the text. Any other
# mode must pass.
INVALID_LIST = 'invalid SPU_LAUNCH_QUIET_IMAGES'
MODES = {
    'env': ('env', {'SPU_EXITTRACE': '7', 'SPU_NO_LS0_END': '1', 'SPU_STEPTRACE': '3', 'SPU_JOBDRAIN': '1'}, None),
    'env-fast': ('env-fast', {'SPU_FAST_DISPATCH': '1'}, None),
    'env-quiet': ('env-quiet', {'SPU_LAUNCH_QUIET_IMAGES': '7'}, None),
    'env-quiet-above': ('env-quiet', {'SPU_LAUNCH_QUIET_IMAGES': '300'}, INVALID_LIST),
    'env-quiet-negative': ('env-quiet', {'SPU_LAUNCH_QUIET_IMAGES': '-1'}, INVALID_LIST),
    'env-quiet-text': ('env-quiet', {'SPU_LAUNCH_QUIET_IMAGES': '7 x'}, INVALID_LIST),
    'fold': ('fold', {}, None),
    'fold-fast': ('fold', {'SPU_FAST_DISPATCH': '1'}, None),
}
LAUNCH_OPTIONS = ['SPU_EXITTRACE', 'SPU_NO_LS0_END', 'SPU_STEPTRACE', 'SPU_STEPTRACE_FROM', 'SPU_JOBDRAIN',
                  'SPU_LAUNCH_QUIET_IMAGES']
# The reads of a switch that the folded gate and the hop hooks must not make.
SWITCH_READS = ['g_spu_ls_watch_n', 'g_spu_ls_probe', 'g_spu_smc_watch', 'g_spu_pm_svc_on', 'spu_owned_observed(',
                'getenv(', 'g_yz_lockstep_on', 'g_spu_launch_options', 'g_spu_stack_reset_n', 'spu_admission_read(']
# The tests of the context state that stay on each call.
KEPT = {
    (GATE, 'spu_native_owned_run_ok'): [
        'ctx->image_id < 0 || !ctx->ls', 'pc >= SPU_LS_SIZE || (pc & 3)', 'ctx->irq_frame || ctx->irq_saved',
        'ctx->int_enable && (ctx->event_status & ctx->event_mask)', 'g_spu_job_dump >= 0',
        'ctx->resident_code[i].image_id', 'g_spu_svc_scope.ctx == ctx'],
    (GATE, 'spu_native_owned_stop_reason'): [
        'if (ctx->image_id < 0) return', 'if (!ctx->ls) return', 'if (pc >= SPU_LS_SIZE) return', 'if (pc & 3) return',
        'if (ctx->irq_frame) return', 'if (ctx->irq_saved) return', 'if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) return',
        'g_spu_ls_watch_n > 0', 'g_spu_ls_probe > 0', 'g_spu_smc_watch > 0', 'spu_owned_observed()',
        'spu_owned_image()', 'g_spu_pm_svc_on', 'ctx->resident_code[i].image_id'],
    (DRAIN, 'spu_task_launch_slow'): [
        'spu_launch_flags()', 'ctx->steps++', '(ctx->pc & SPU_LS_MASK) == 0', '!ctx->policy_mode && ctx->image_id > 0',
        'ctx->image_id == s_t', 'g_pm_flow_ctx == (void*)ctx',
        'if (!(g_spu_admission & SPU_ADM_NO_STACK_RESET)) spu_check_stack_reset(ctx, (void (*)(spu_context*))fn);'],
    (DRAIN, 'spu_task_launch_check'): [
        'if (fast < 0) fast = spu_fast_dispatch_init();', 'fast && (ctx->pc & SPU_LS_MASK) && g_pm_flow_ctx != (void*)ctx',
        'if (!ctx->policy_mode && ctx->host_depth && !(g_spu_admission & SPU_ADM_NO_STACK_RESET))',
        'spu_check_stack_reset(ctx, (void (*)(spu_context*))fn)', '++ctx->steps',
        'spu_task_launch_slow(ctx, fn)'],
    (HOP, 'spu_hop_launch'): ['ctx->policy_mode ? SPU_ADM_LAUNCH_QUIET_POLICY', 'g_pm_flow_ctx != (void*)ctx', '++ctx->steps',
                              'spu_task_launch_check(ctx, fn);', 'admission & SPU_ADM_LAUNCH_QUIET_IMAGE) && !ctx->policy_mode',
                              'quiet = spu_launch_image_quiet(ctx->image_id);'],
    (HOP, 'spu_hop_lockstep'): ['g_spu_admission & SPU_ADM_NO_LOCKSTEP', 'yz_lockstep_tick(ctx);'],
    (CHANNELS, 'spu_check_stack_reset'): ['!ctx->host_depth || !s_spu_halt_armed || ctx->policy_mode',
                                          'ctx->pc == s_stack_reset[i].entry'],
    (CHANNELS, 'spu_pm_svc_can_run'): ['pm_svc_active(ctx)', 's_svc.code[i][0] && pc < s_svc.code[i][1]'],
    (LOCK, 'yz_lockstep_tick'): ['ls_hot()', '++ctx->lockstep_quantum_ctr'],
    (HOP, 'spu_launch_image_quiet'): ['id < SPU_LAUNCH_QUIET_MAX', 'g_spu_launch_quiet[id >> 6]) >> (id & 63)'],
    (GATE, 'spu_admission_read'): ['if (!(trace | stack) && (launch & SPU_LAUNCH_QUIET_IMAGES)) admission |= SPU_ADM_LAUNCH_QUIET_IMAGE;'],
    (DRAIN, 'spu_launch_flags_init'): ['if (spu_launch_quiet_read(getenv("SPU_LAUNCH_QUIET_IMAGES"))) flags |= SPU_LAUNCH_QUIET_IMAGES;'],
    (DRAIN, 'spu_launch_quiet_read'): ['if (end == list || id < 0 || id >= SPU_LAUNCH_QUIET_MAX) {',
                                       'invalid SPU_LAUNCH_QUIET_IMAGES', 'abort();',
                                       'spu_launch_quiet_store(&g_spu_launch_quiet[i], bits[i]);'],
}
# The functions of a hop: no environment read on a call.
HOT = [(GATE, ['spu_native_owned_run_ok', 'spu_native_owned_can_run', 'spu_admission_read', 'spu_native_owned_stop_reason']),
       (HOP, ['spu_hop_lockstep', 'spu_hop_launch', 'spu_launch_image_quiet']),
       (DRAIN, ['spu_task_launch_check', 'spu_task_launch_slow', 'spu_launch_quiet_read']),
       (CHANNELS, ['spu_check_stack_reset', 'spu_pm_svc_can_run']), (LOCK, ['yz_lockstep_tick', 'ls_hot'])]
LAUNCH_SKIP = '@launch_skip@'   # the skip block of spu_hop_launch
FAST_STACK_RESET = ('        if (!ctx->policy_mode && ctx->host_depth && !(g_spu_admission & SPU_ADM_NO_STACK_RESET)) {\n'
                    '            extern void spu_check_stack_reset(spu_context*, void (*)(spu_context*));\n'
                    '            spu_check_stack_reset(ctx, (void (*)(spu_context*))fn);\n'
                    '        }\n')
MUTANTS = {
    # A switch that a call reads again: the fold is undone.
    'tick-call-per-hop': [(HOP, '    if (__builtin_expect(g_spu_admission & SPU_ADM_NO_LOCKSTEP, 1)) return;\n', '')],
    'launch-call-per-hop': [(HOP, LAUNCH_SKIP, '')],
    'fast-switch-read-per-call': [(DRAIN, '    int fast = __atomic_load_n(&s_fast_dispatch, __ATOMIC_RELAXED);\n'
                                   '    if (fast < 0) fast = spu_fast_dispatch_init();\n', '    int fast = spu_fast_dispatch_init();\n')],
    'service-switch-per-call': [(GATE, '    return (admission & SPU_ADM_SVC) && g_spu_svc_scope.ctx == ctx && spu_pm_svc_can_run(ctx,pc);\n',
                                '    return g_spu_pm_svc_on && spu_pm_svc_can_run(ctx,pc);\n')],
    'stop-switches-per-call': [(GATE, '        (admission & SPU_ADM_STOP)) return 0;\n',
                               '        g_spu_ls_watch_n > 0 || g_spu_ls_probe > 0 || g_spu_smc_watch > 0 ||\n'
                               '        spu_owned_observed()) return 0;\n')],
    # A folded check that ignores one switch.
    'lockstep-switch-ignored': [(GATE, '    if (lockstep == 0) admission |= SPU_ADM_NO_LOCKSTEP;\n',
                                 '    admission |= SPU_ADM_NO_LOCKSTEP;\n')],
    'ls0-end-switch-ignored': [(GATE, '    if (launch & SPU_LAUNCH_NO_LS0_END) admission |= SPU_ADM_NO_LS0_END;\n', '')],
    'trace-option-ignored': [(GATE, '    if (!(trace | (launch & SPU_LAUNCH_JOBDRAIN))) admission |= SPU_ADM_LAUNCH_QUIET_POLICY;\n',
                             '    admission |= SPU_ADM_LAUNCH_QUIET_POLICY;\n')],
    'stack-entry-ignored': [(GATE, '    if (!(trace | stack) && (launch & SPU_LAUNCH_NO_LS0_END)) admission |= SPU_ADM_LAUNCH_QUIET_JOB;\n',
                            '    if (launch & SPU_LAUNCH_NO_LS0_END) admission |= SPU_ADM_LAUNCH_QUIET_JOB;\n')],
    'probe-switch-ignored': [(GATE, '        if (g_spu_job_dump > 0) admission |= SPU_ADM_PROBE;\n', '')],
    'watch-switch-ignored': [(GATE, '        if (g_spu_ls_watch_n > 0 || g_spu_ls_probe > 0 || g_spu_smc_watch > 0 ||\n',
                              '        if (g_spu_ls_watch_n > 0 || g_spu_ls_probe > 0 ||\n')],
    'observed-switch-ignored': [(GATE, '            spu_owned_observed()) admission |= SPU_ADM_STOP;',
                                '            0) admission |= SPU_ADM_STOP;')],
    'image-switch-ignored': [(GATE, '        if (spu_owned_image()) admission |= SPU_ADM_IMAGE;\n', '')],
    'service-switch-ignored': [(GATE, '        if (g_spu_pm_svc_on) admission |= SPU_ADM_SVC;\n', '')],
    # A check of mutable state that the word holds in its place.
    'interrupt-registers-not-per-call': [(GATE, '        pc >= SPU_LS_SIZE || (pc & 3) || ctx->irq_frame || ctx->irq_saved ||\n',
                                          '        pc >= SPU_LS_SIZE || (pc & 3) ||\n')],
    'pending-interrupt-not-per-call': [(GATE, '        (ctx->int_enable && (ctx->event_status & ctx->event_mask)) ||\n', '')],
    'stop-list-loses-irq-frame': [(GATE, '    if (ctx->irq_frame) return SPU_STOP_IRQ_FRAME;\n', '')],
    'policy-fixed-for-job': [(HOP, '(ctx->policy_mode ? SPU_ADM_LAUNCH_QUIET_POLICY', '(1 ? SPU_ADM_LAUNCH_QUIET_POLICY')],
    'flow-record-not-per-hop': [(HOP, '    if (__builtin_expect(quiet && g_pm_flow_ctx != (void*)ctx, 1)) {\n', '    if (__builtin_expect(quiet && 1, 1)) {\n')],
    'steps-not-counted': [(HOP, '        if (!(admission & SPU_ADM_NO_LS0_END)) ++ctx->steps;\n', '')],
    'fast-path-stack-reset-dropped': [(DRAIN, FAST_STACK_RESET, '')],
    # The stack-reset scan runs while an entry is registered, and only then.
    'launch-stack-reset-always-skipped': [(DRAIN, '    if (!(g_spu_admission & SPU_ADM_NO_STACK_RESET)) spu_check_stack_reset(ctx, (void (*)(spu_context*))fn);\n',
                                         '    if (0) spu_check_stack_reset(ctx, (void (*)(spu_context*))fn);\n')],
    'launch-stack-reset-always-called': [(DRAIN, '    if (!(g_spu_admission & SPU_ADM_NO_STACK_RESET)) spu_check_stack_reset(ctx, (void (*)(spu_context*))fn);\n',
                                        '    if (1) spu_check_stack_reset(ctx, (void (*)(spu_context*))fn);\n')],
    'fast-stack-reset-always-skipped': [(DRAIN, '        if (!ctx->policy_mode && ctx->host_depth && !(g_spu_admission & SPU_ADM_NO_STACK_RESET)) {\n', '        if (0) {\n')],
    'fast-stack-reset-always-called': [(DRAIN, '        if (!ctx->policy_mode && ctx->host_depth && !(g_spu_admission & SPU_ADM_NO_STACK_RESET)) {\n', '        if (!ctx->policy_mode && ctx->host_depth) {\n')],
    'fast-path-does-not-count-steps': [(DRAIN, '        ++ctx->steps;\n        return;\n    }\n    spu_task_launch_slow(ctx, fn);\n',
                                       '        return;\n    }\n    spu_task_launch_slow(ctx, fn);\n')],
    'fast-path-skips-ls0-end': [(DRAIN, '    if (fast && (ctx->pc & SPU_LS_MASK) && g_pm_flow_ctx != (void*)ctx) {\n',
                                '    if (fast && g_pm_flow_ctx != (void*)ctx) {\n')],
    'ls0-end-test-dropped': [(DRAIN, '    if (!(flags & SPU_LAUNCH_NO_LS0_END) && ctx->steps++ && (ctx->pc & SPU_LS_MASK) == 0 &&\n'
                             '        !ctx->policy_mode && ctx->image_id > 0) {\n', '    if (0) {\n')],
    # A word taken before a switch was read.
    'word-before-probes-read': [(GATE, 'g_spu_ls_watch_n >= 0 && g_spu_ls_probe >= 0 && g_spu_smc_watch >= 0 &&', '1 &&')],
    'word-before-dump-read': [(GATE, '    if (g_spu_job_dump && g_spu_ls_watch_n >= 0', '    if (1 && g_spu_ls_watch_n >= 0')],
    'word-before-owned-read': [(GATE, '        spu_owned_word_load(&g_spu_native_owned_observed) && spu_owned_word_load(&g_spu_native_owned_image)) {\n',
                               '        1) {\n')],
    'word-before-lockstep-read': [(GATE, '    if (lockstep == 0) admission |= SPU_ADM_NO_LOCKSTEP;\n',
                                   '    if (lockstep <= 0) admission |= SPU_ADM_NO_LOCKSTEP;\n')],
    'word-before-launch-read': [(GATE, '    if (launch) {\n', '    if (1) {\n')],
    # A publication that does not take the word again.
    'launch-options-not-published': [(DRAIN, '    spu_admission_retake();\n    return flags;\n', '    return flags;\n')],
    'lockstep-not-published': [(LOCK, '    g_yz_lockstep_on = on;\n    spu_admission_retake();', '    g_yz_lockstep_on = on;')],
    'stack-entry-not-published': [(CHANNELS, '    /* The entry is stored: the admission word is taken again after the count. */\n    spu_admission_retake();\n', '')],
    'service-switch-not-published': [(CHANNELS, '    g_spu_pm_svc_on = on;\n    spu_admission_retake();\n', '    g_spu_pm_svc_on = on;\n')],
    # The resolver tail of spu_indirect_branch and the job start.
    'resolver-stack-reset-always-skipped': [(CHANNELS, 'if (!(g_spu_admission & SPU_ADM_NO_STACK_RESET)) spu_check_stack_reset(ctx, fn);',
                                            'if (0) spu_check_stack_reset(ctx, fn);')],
    'job-start-take-removed': [(CHANNELS, '    (void)spu_admission();\n', '')],
    # SPU_LAUNCH_QUIET_IMAGES: the skip is for the named job images only.
    'quiet-image-skip-for-every-image': [(HOP, '        quiet = spu_launch_image_quiet(ctx->image_id);\n', '        quiet = 1;\n')],
    'quiet-image-check-still-runs': [(HOP, '        quiet = spu_launch_image_quiet(ctx->image_id);\n', '        quiet = 0;\n')],
    'quiet-image-other-image-read': [(HOP, 'quiet = spu_launch_image_quiet(ctx->image_id);', 'quiet = spu_launch_image_quiet(7);')],
    'quiet-image-list-read-per-call': [(HOP, '    const int admission = g_spu_admission;\n',
                                        '    const int admission = g_spu_admission | (getenv("SPU_LAUNCH_QUIET_IMAGES") ? 0 : 0);\n')],
    'quiet-image-reader-read-per-call': [(GATE, '        if (!(trace | stack) && (launch & SPU_LAUNCH_QUIET_IMAGES)) admission |= SPU_ADM_LAUNCH_QUIET_IMAGE;\n',
                                          '        if (!(trace | stack) && getenv("SPU_LAUNCH_QUIET_IMAGES")) admission |= SPU_ADM_LAUNCH_QUIET_IMAGE;\n')],
    'quiet-image-trace-ignored': [(GATE, 'if (!(trace | stack) && (launch & SPU_LAUNCH_QUIET_IMAGES)) admission',
                                  'if ((launch & SPU_LAUNCH_QUIET_IMAGES)) admission')],
    'quiet-image-stack-entry-ignored': [(GATE, 'if (!(trace | stack) && (launch & SPU_LAUNCH_QUIET_IMAGES)) admission',
                                        'if (!(trace) && (launch & SPU_LAUNCH_QUIET_IMAGES)) admission')],
    'quiet-image-list-applied-to-policy': [(HOP, 'admission & SPU_ADM_LAUNCH_QUIET_IMAGE) && !ctx->policy_mode, 0))',
                                            'admission & SPU_ADM_LAUNCH_QUIET_IMAGE), 0))')],
    'quiet-image-bit-ignored': [(HOP, 'g_spu_launch_quiet[id >> 6]) >> (id & 63)) & 1u);', 'g_spu_launch_quiet[id >> 6]) >> 0) & 1u);')],
    'quiet-image-word-ignored': [(HOP, 'g_spu_launch_quiet[id >> 6]', 'g_spu_launch_quiet[0]')],
    'quiet-image-range-not-checked': [(HOP, 'return id < SPU_LAUNCH_QUIET_MAX &&', 'return id < 16 * SPU_LAUNCH_QUIET_MAX &&')],
    'quiet-image-parser-accepts-high-id': [(DRAIN, 'if (end == list || id < 0 || id >= SPU_LAUNCH_QUIET_MAX) {', 'if (end == list || id < 0) {')],
    'quiet-image-parser-accepts-negative': [(DRAIN, 'if (end == list || id < 0 || id >= SPU_LAUNCH_QUIET_MAX) {', 'if (end == list || id >= SPU_LAUNCH_QUIET_MAX) {')],
    'quiet-image-parser-accepts-text': [(DRAIN, 'if (end == list || id < 0 || id >= SPU_LAUNCH_QUIET_MAX) {', 'if (id < 0 || id >= SPU_LAUNCH_QUIET_MAX) {')],
    'quiet-image-list-not-read': [(DRAIN, '    if (spu_launch_quiet_read(getenv("SPU_LAUNCH_QUIET_IMAGES"))) flags |= SPU_LAUNCH_QUIET_IMAGES;\n', '')],
    'quiet-image-list-read-after-publish': [(DRAIN, '    if (spu_launch_quiet_read(getenv("SPU_LAUNCH_QUIET_IMAGES"))) flags |= SPU_LAUNCH_QUIET_IMAGES;\n', ''),
                                           (DRAIN, '#endif\n    /* The admission word takes these options',
                                            '#endif\n    if (spu_launch_quiet_read(getenv("SPU_LAUNCH_QUIET_IMAGES"))) flags |= SPU_LAUNCH_QUIET_IMAGES;\n'
                                            '    /* The admission word takes these options')],
    'quiet-image-empty-list-sets-flag': [(DRAIN, 'spu_launch_quiet_store(&g_spu_launch_quiet[i], bits[i]);\n    return any;\n',
                                          'spu_launch_quiet_store(&g_spu_launch_quiet[i], bits[i]);\n    return 1;\n')],
}


def function_body(text, name):
    """The definition of `name` in `text`, or None."""
    m = re.search(r'^[^\n;]*\b' + re.escape(name) + r'\s*\([^;{]*\)\s*\{', text, re.M)
    if not m:
        return None
    i = m.end(); depth = 1; n = len(text)
    while depth and i < n:            # skip comments and string literals
        c = text[i]
        if text.startswith('//', i):
            i = text.find('\n', i); i = n if i < 0 else i
        elif text.startswith('/*', i):
            i = text.find('*/', i + 2) + 2
        elif c in '"\'':
            i += 1
            while i < n and text[i] != c:
                i += 2 if text[i] == '\\' else 1
            i += 1
        else:
            depth += (c == '{') - (c == '}'); i += 1
    return text[m.start():i]


def launch_skip(text):
    """The block of spu_hop_launch that skips the call."""
    start = text.index('    if (__builtin_expect(quiet && g_pm_flow_ctx != (void*)ctx, 1)) {\n')
    return text[start:text.index('    spu_task_launch_check(ctx, fn);\n', start)]


def launch_block(drain):
    """The production option readers and spu_task_launch_check: from the step ring
    to the end of the function."""
    body = function_body(drain, 'spu_task_launch_check')
    assert body, 'spu_task_launch_check not found'
    start = drain.index('static _Thread_local uint32_t t_recent[32];')
    return drain[start:drain.index(body) + len(body)]


def audit(sources):
    """The rules of the fold that the production text breaks."""
    bad = []
    for source, names in HOT:
        for name in names:
            body = function_body(sources[source], name)
            if body is None:
                bad.append(f'{source}: {name} not found')
            elif 'getenv(' in body:
                bad.append(f'{source}: {name} reads the environment on a call')
    body = function_body(sources[GATE], 'spu_native_owned_run_ok')
    bad += [GATE + ': spu_native_owned_run_ok reads ' + s + ' on a call' for s in SWITCH_READS if body and s in body]
    for name in ('spu_hop_lockstep', 'spu_hop_launch'):
        body = function_body(sources[HOP], name)
        bad += [HOP + ': ' + name + ' holds ' + s for s in ('spu_admission(', 'spu_admission_read(', 'spu_native_owned_')
                if body and s in body]
    for (source, name), kept in KEPT.items():
        body = function_body(sources[source], name)
        if body is None:
            bad.append(f'{source}: {name} not found')
            continue
        bad += [f'{source}: {name} lost {s}' for s in kept if s not in body]
    bad += [DRAIN + f': getenv("{name}") is read {sources[DRAIN].count("getenv(\"%s\")" % name)} times'
            for name in LAUNCH_OPTIONS if sources[DRAIN].count('getenv("%s")' % name) != 1]
    if sources[DRAIN].count('getenv("SPU_FAST_DISPATCH")') != 1:
        bad.append(DRAIN + ': getenv("SPU_FAST_DISPATCH") is not read one time')
    body = function_body(sources[GATE], 'spu_admission_read')
    if body is not None:
        bad += [GATE + ': spu_admission_read reads a switch ' + s
                for s in ('getenv(', 'spu_native_owned_policy(', 'spu_native_owned_can_run(', 'spu_native_owned_run_ok(',
                          'spu_native_owned_enabled(', 'spu_ls_gate_init(') if s in body]
    for name, source, write in (('spu_launch_flags_init', DRAIN, 'g_spu_launch_options, flags'),
                                ('ls_arm_now', LOCK, 'g_yz_lockstep_on = on;'),
                                ('spu_register_stack_reset_entry', CHANNELS, 's_stack_reset[g_spu_stack_reset_n++].image_id'),
                                ('spu_pm_services_register', CHANNELS, 'g_spu_pm_svc_on = on;')):
        body = function_body(sources[source], name)
        if body is None:
            bad.append(f'{source}: {name} not found')
        elif body.count('spu_admission_retake();') != (3 if name == 'spu_pm_services_register' else 1):
            bad.append(f'{source}: {name} writes a switch and does not take the admission word again')
        elif name != 'spu_pm_services_register' and body.index('spu_admission_retake();') < body.index(write):
            bad.append(f'{source}: {name} takes the admission word again before its last write')
    body = function_body(sources[DRAIN], 'spu_launch_flags_init')
    if body and 'spu_launch_quiet_read(' in body and body.index('spu_launch_quiet_read(') > body.index('g_spu_launch_options, flags'):
        bad.append(DRAIN + ': spu_launch_flags_init publishes the options before the list is read')
    if sources[HOP].count('SPU_GATE uint64_t g_spu_launch_quiet[SPU_LAUNCH_QUIET_MAX / 64] = {0, 0, 0, 0};') != 1:
        bad.append(HOP + ': the list of SPU_LAUNCH_QUIET_IMAGES is not one merged definition')
    m = re.search(r'#define SPU_DRAIN\(ctx\) do \{(.*?)\n\} while \(0\)', sources[HOP], re.S)
    if not m:
        bad.append(HOP + ': SPU_DRAIN not found')
    else:
        bad += [HOP + ': SPU_DRAIN lost ' + s for s in ('spu_hop_lockstep(ctx);', 'spu_hop_launch((ctx), (void*)_tf);')
                if s not in m.group(1)]
        bad += [HOP + ': SPU_DRAIN calls ' + s for s in ('yz_lockstep_tick(', 'spu_task_launch_check(') if s in m.group(1)]
    body = function_body(sources[DRAIN], 'spu_drain_call_scoped_body')
    if body is not None:
        bad += [DRAIN + ': spu_drain_call_scoped_body lost ' + s
                for s in ('spu_hop_lockstep(ctx);', 'spu_hop_launch(ctx, (void*)fn);') if s not in body]
        bad += [DRAIN + ': spu_drain_call_scoped_body calls ' + s
                for s in ('yz_lockstep_tick(', 'spu_task_launch_check(') if s in body]
    else:
        bad.append(DRAIN + ': spu_drain_call_scoped_body not found')
    if sources[HOP].count('SPU_GATE volatile int g_yz_lockstep_on = -1;') != 1 or 'int g_yz_lockstep_on = -1' in sources[LOCK]:
        bad.append('the lockstep switch is not one merged definition in ' + HOP)
    if sources[CHANNELS].count('if (!(g_spu_admission & SPU_ADM_NO_STACK_RESET)) spu_check_stack_reset(ctx, fn);') != 1:
        bad.append(CHANNELS + ': spu_indirect_branch must call spu_check_stack_reset unless no entry is registered')
    body = function_body(sources[CHANNELS], 'spu_run_with_halt')
    if body is None or '(void)spu_admission();' not in body:
        bad.append(CHANNELS + ': spu_run_with_halt does not take the admission word')
    return bad


def stage(out, label, sources):
    """A copy of the production SPU sources with the changed texts, the launch
    block and ls_arm_now."""
    d = out / label
    shutil.copytree(ROOT / 'runtime/spu', d / 'runtime/spu')
    shutil.copytree(ROOT / 'include', d / 'include')
    shutil.copytree(ROOT / 'runtime/platform', d / 'runtime/platform')
    for name in FILES:
        (d / name).write_text(sources[name], encoding='utf-8', newline='\n')
    (d / 'runtime/spu/launch_block.inc').write_text(launch_block(sources[DRAIN]), encoding='utf-8', newline='\n')
    (d / 'runtime/spu/lockstep_arm.inc').write_text(function_body(sources[LOCK], 'ls_arm_now') + '\n', encoding='utf-8',
                                                    newline='\n')
    return d


def build(d):
    exe = d / ('fixture.exe' if os.name == 'nt' else 'fixture')
    if os.name == 'nt':
        compiler = os.environ.get('MV_CLANG') or shutil.which('clang-cl')
        if not compiler:
            raise SystemExit('clang-cl plus the Visual Studio developer environment is required')
        command = [compiler, '/nologo', '/TC', '/std:c17', '/O2', '/UNDEBUG', '/I' + str(d / 'runtime/spu'),
                   '/Fo' + str(d) + os.sep, '/Fe' + str(exe), str(FIXTURE)]
    else:
        compiler = os.environ.get('CC') or shutil.which('cc')
        if not compiler:
            raise SystemExit('C compiler required')
        command = [compiler, '-std=gnu17', '-O2', '-UNDEBUG', '-I' + str(d / 'runtime/spu'), str(FIXTURE), '-o', str(exe)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=300)
    log = result.stdout + result.stderr
    (d / 'build.log').write_text(log, encoding='utf-8')
    return exe, result.returncode, log


def run(exe, mode):
    """One mode of the fixture. `passed` holds its rule: exit 0, or a stop with the text."""
    argument, switches, stop = MODES[mode]
    env = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'MOTORSTORM_'))}
    env.update(switches)
    try:
        result = subprocess.run([str(exe), argument], capture_output=True, text=True, timeout=30, env=env)
        code, output = result.returncode, result.stdout + result.stderr
    except subprocess.TimeoutExpired as error:      # a loop that does not end
        def text(part):
            return part.decode(errors='replace') if isinstance(part, bytes) else (part or '')
        code, output = 'timeout', text(error.stdout) + text(error.stderr)
    lines = output.splitlines()
    hits = [line for line in lines if stop and stop in line][:1]
    return dict(mode=mode, returncode=code, passed=(code != 0 and bool(hits)) if stop else code == 0,
                fail=[line for line in lines if line.startswith('FAIL')][:2], stop=hits,
                text=[line for line in lines if line.startswith('PASS')][:1])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--production-only', action='store_true', help='Skip the source mutants')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    out = (args.output or ROOT / 'temp/checks' / ('spu-admission-fold-' + str(time.time_ns()))).resolve()
    out.mkdir(parents=True, exist_ok=False)
    sources = {name: (ROOT / name).read_text(encoding='utf-8') for name in FILES}
    report: dict = dict(fixture_sha256=hashlib.sha256(FIXTURE.read_bytes()).hexdigest(),
                  checker_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                  sources={name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in FILES})
    ok = True

    def check(label, changed):
        """Build and run one text. Returns (ok, record)."""
        problems = audit(changed)
        exe, code, log = build(stage(out, label, changed))
        record = dict(audit=problems, build=code, modes={})
        if code:
            print(label + ': BUILD FAILED\n' + '\n'.join(x for x in log.splitlines() if 'error' in x.lower())[-1500:])
            return False, record
        for mode in MODES:
            rec = run(exe, mode)
            record['modes'][mode] = rec
            if not rec['passed']:
                print(label + ' ' + mode + ': FAIL ' + (' | '.join(rec['fail'] + rec['text'] + rec['stop']) or str(rec['returncode'])))
        passed = all(rec['passed'] for rec in record['modes'].values())
        return passed and not problems, record

    ok, record = check('production', sources)
    report['production'] = record
    print('audit: ' + ('the folded checks read no switch on a call' if not record['audit'] else 'FAIL ' + '; '.join(record['audit'])))
    for mode, rec in record['modes'].items():
        print('production ' + mode + ': ' + (' | '.join(rec['text'] + rec['stop']) if rec['passed']
                                            else 'FAIL ' + ' | '.join(rec['fail'] + rec['text'] + rec['stop'])))
    if not args.production_only:
        report['mutants'] = {}
        for name, patches in MUTANTS.items():
            changed = dict(sources)
            try:
                for target, old, new in patches:
                    if old == LAUNCH_SKIP:
                        old = launch_skip(changed[HOP])
                    assert changed[target].count(old) == 1, (target, old)
                    changed[target] = changed[target].replace(old, new)
            except AssertionError as error:
                report['mutants'][name] = dict(rejected=False, by='patch', error=str(error)[:300])
                print(f'mutant {name}: PATCH TEXT NOT UNIQUE: {str(error)[:200]}')
                ok = False
                continue
            named = audit(changed)
            _, record = check('mutant-' + name, changed)
            failing = [mode for mode, rec in record.get('modes', {}).items() if not rec['passed']]
            by = [k for k, hit in (('audit', named), ('build', record['build'] != 0), ('fixture', failing)) if hit]
            report['mutants'][name] = dict(rejected=bool(by), by=by, audit=named, modes=record.get('modes'))
            if by:
                print(f'mutant {name}: rejected by ' + ' and '.join(by))
            else:
                print(f'mutant {name}: SURVIVED')
                ok = False
    report['status'] = 'PASS' if ok else 'FAIL'
    (out / 'result.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    print(report['status'] + ' spu_admission_fold ' + str(out))
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
