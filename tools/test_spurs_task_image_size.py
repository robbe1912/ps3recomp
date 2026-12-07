#!/usr/bin/env python3
"""Execute the production task image size helpers of libs/spurs/cellSpurs.c
with the production spu_elf_image_size of runtime/spu/spu_workload.c in
libs/spurs/tests/test_spurs_task_image_size.c, and reject source mutants that
return a size without a measurement or read the trace switch more than once.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / 'libs/spurs/tests/test_spurs_task_image_size.c'
PLATFORM = ROOT / 'runtime/platform'
HELPERS = ROOT / 'libs/spurs/cellSpurs.c'
WORKLOAD = ROOT / 'runtime/spu/spu_workload.c'
BLOCK = '/* SPURS_TASKSET_TRACE does not change while the game runs.'
HIT = ('    if (image == s_task_image &&\n'
       '        !memcmp(image, s_task_image_header, sizeof s_task_image_header) &&\n'
       '        !memcmp(image + s_task_image_at[0], s_task_image_tables[0], s_task_image_bytes[0]) &&\n'
       '        !memcmp(image + s_task_image_at[1], s_task_image_tables[1], s_task_image_bytes[1])) {\n')
RULE = ('    if (entry[0] < 0x14u || entry[1] < 0x18u) return size;\n'
        '    for (int t = 0; t < 2; t++)\n'
        '        if (bytes[t] > TASK_IMAGE_TABLE_MAX || (uint64_t)at[t] + bytes[t] > TASK_IMAGE_BYTES)\n'
        '            return size;\n')
# Each drops one guard; the fixture must fail on every one.
MUTANTS = [
    ('header-not-compared',
     HIT, HIT.replace('        !memcmp(image, s_task_image_header, sizeof s_task_image_header) &&\n', '')),
    ('program-headers-not-compared',
     HIT, HIT.replace('        !memcmp(image + s_task_image_at[0], s_task_image_tables[0], '
                      's_task_image_bytes[0]) &&\n', '        1 &&\n')),
    ('tables-not-compared', HIT, '    if (image == s_task_image) {\n'),
    ('kept-at-first-measurement',
     '    int twice = image == s_task_image_prev;\n', '    int twice = 1;\n'),
    ('table-limit-ignored',
     RULE, RULE.replace('bytes[t] > TASK_IMAGE_TABLE_MAX || ', '')),
    ('table-outside-limit-ignored',
     RULE, RULE.replace(' || (uint64_t)at[t] + bytes[t] > TASK_IMAGE_BYTES', '')),
    ('entry-size-rule-ignored',
     RULE, RULE.replace('entry[0] < 0x14u || entry[1] < 0x18u', '0')),
    ('trace-read-every-time', '    static int enabled = -1;\n', '    int enabled = -1;\n'),
    ('limit-changed',
     '    size_t size = spu_elf_image_size(image, TASK_IMAGE_BYTES);\n',
     '    size_t size = spu_elf_image_size(image, TASK_IMAGE_BYTES - 1u);\n'),
]
MODES = [([], {}), (['--trace-unset'], {}), (['--trace-set'], {'SPURS_TASKSET_TRACE': '1'}),
         (['--threads'], {})]


def read(path):
    return path.read_text(encoding='utf-8').replace('\r\n', '\n')


def run(args, env=None, timeout=120):
    """A run that does not end in time is a failure with the reason 'timeout'."""
    try:
        return subprocess.run(args, capture_output=True, text=True, timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(args, 124, '', 'FAIL timeout after %d s\n' % timeout)


def function(text, head):
    """Text of the function whose line starts with `head`. Braces inside
    comments and literals do not count."""
    at = text.index(head)
    mask = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
                  lambda m: ' ' * len(m.group(0)), text[at:], flags=re.S)
    end = mask.index('{')
    depth = 0
    for end, ch in enumerate(mask[end:], end):
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
            if not depth:
                return text[at:at + end + 1]
    raise SystemExit('FAIL source: no end of function ' + head)


def production():
    helpers, workload = read(HELPERS), read(WORKLOAD)
    block = helpers[helpers.index(BLOCK):]
    size = 'static size_t task_image_size(const uint8_t* image)'
    block = block[:block.index(size) + len(function(block, size))]
    loader = '\n\n'.join(function(workload, head) for head in (
        'static uint16_t rd_be16(const uint8_t* p)', 'static uint32_t rd_be32(const uint8_t* p)',
        'size_t spu_elf_image_size(const uint8_t* image, size_t max_avail)'))
    create = function(helpers, 's32 cellSpursCreateTask(CellSpursTaskset* taskset, CellSpursTaskId* taskId,')
    if create.count('if (taskset_trace_enabled()) {') != 1 or (
            'getenv(' in create and 'static int task_log = -1;' not in create):
        raise SystemExit('FAIL source: cellSpursCreateTask must read the trace switch through the helper')
    if create.count('size_t sz = task_image_size(host_elf);') != 1 or 'spu_elf_image_size(' in create:
        raise SystemExit('FAIL source: cellSpursCreateTask must take the image size from the helper')
    # The switch may also be read outside the helper by a one-time static cache
    # (the #374 opt-in task log reads it once for its success line). Every read
    # must sit behind such a cache: a read with no cache would call getenv on
    # every task, the cost the helper removes.
    caches = ('static int enabled = -1;' in helpers) + ('static int task_log = -1;' in helpers)
    if helpers.count('getenv("SPURS_TASKSET_TRACE")') != caches or \
            block.count('#define TASK_IMAGE_BYTES 0x200000u') != 1:
        raise SystemExit('FAIL source: every read of the switch is a one-time cache, and a 2 MiB limit')
    return block, loader


def first_errors(text):
    """The first compiler errors, or the last lines of a link failure."""
    lines = [l for l in text.splitlines() if l.strip()]
    hits = [l for l in lines if 'error' in l or 'undefined' in l or 'referenced' in l]
    return '\n'.join(l[:300] for l in (hits[:8] if len(hits) > 1 else lines[-10:]))

def build_run(root, name, block, loader, cc):
    """Build and run one variant in every mode. The state is 'pass', 'fail'
    (the fixture reports a failed case) or 'build' (the variant does not
    compile)."""
    d = root / name
    d.mkdir()
    src, exe = d / 'check.c', d / ('check.exe' if os.name == 'nt' else 'check')
    src.write_text(FIXTURE.read_text(encoding='utf-8')
                   .replace('@WORKLOAD@', loader).replace('@PRODUCTION@', block), encoding='utf-8')
    cmd = [cc, '-std=gnu17', '-O2', '-I', str(PLATFORM), str(src), str(PLATFORM / 'win32_compat.c'),
           '-o', str(exe)]
    if os.name != 'nt':
        cmd.insert(1, '-pthread')
    build = run(cmd, timeout=180)
    if build.returncode:
        return 'build', 'build failed: ' + first_errors(build.stderr + build.stdout)
    clean = {k: v for k, v in os.environ.items() if not k.startswith('SPURS_')}
    fails = []
    for args, extra in MODES:
        done = run([str(exe)] + args, env={**clean, **extra})
        fails += [l for l in done.stderr.splitlines() if l.startswith('FAIL')]
        if done.returncode:
            fails.append(' '.join(args) + ': exit ' + str(done.returncode))
    return ('pass' if not fails else 'fail'), '; '.join(fails)


def main():
    cc = shutil.which(os.environ.get('CC', 'clang'))
    if not cc:
        raise SystemExit('FAIL: no C compiler')
    text = FIXTURE.read_text(encoding='utf-8')
    if text.count('@WORKLOAD@') != 1 or text.count('@PRODUCTION@') != 1:
        raise SystemExit('FAIL source: the fixture must hold each placeholder once')
    block, loader = production()
    print('PASS source: cellSpursCreateTask reads the switch once and takes the kept size')
    ok = True
    with tempfile.TemporaryDirectory() as tmp:
        state, why = build_run(Path(tmp), 'current', block, loader, cc)
        ok = state == 'pass'
        print(state.upper() + ' current helpers: ' + why)
        for name, old, new in MUTANTS:
            if block.count(old) != 1:
                raise SystemExit('FAIL source: anchor of ' + name + ' found ' + str(block.count(old)))
            # A mutant is rejected when the fixture fails, not when it does not compile.
            state, why = build_run(Path(tmp), name, block.replace(old, new), loader, cc)
            caught = state == 'fail'
            print(('PASS' if caught else 'FAIL') + ' mutant ' + name + ': ' +
                  (('rejected: ' + why) if caught else (state + ': ' + why)))
            ok = ok and caught
    if not ok:
        raise SystemExit(1)
    print('PASS: task image size and', len(MUTANTS), 'mutants rejected')


if __name__ == '__main__':
    main()
