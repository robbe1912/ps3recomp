#!/usr/bin/env python3
"""Execute the production channel write of spu_channels.c (spu_wrch_channel)
in a fixture. A write of an MFC parameter channel must latch the value that
mfc_channel_write latches, must not look the MFC engine up, must count in the
channel history, and must leave the command write on its path to the engine.
The test also rejects source mutants of that function. Exit 1 on a failure."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SPU = ROOT / 'runtime/spu'
PLATFORM = ROOT / 'runtime/platform'
FIXTURE = ROOT / 'runtime/spu/tests/test_spu_wrch_registers.c'
HEADS = ('static int channel_is_mfc(uint32_t ch)',
         'static inline int spu_mfc_fast_write(spu_context* ctx, uint32_t channel, uint32_t v)',
         'static void spu_wrch_channel(spu_context* ctx, uint32_t channel, u128 value)')
BLOCK_START = '    /* The MFC parameter channels only latch a value in the context (see\n'
BLOCK_END = '    default: break;\n    }\n'
PARAMETERS = (('MFC_LSA', 'mfc_lsa'), ('MFC_EAH', 'mfc_eah'), ('MFC_EAL', 'mfc_eal'),
               ('MFC_Size', 'mfc_size'), ('MFC_TagID', 'mfc_tag'),
               ('MFC_WrTagMask', 'mfc_tag_mask'))
# Channel numbers of the six parameter channels for the channel history.
HISTORY = ('wrch ch16 1', 'wrch ch17 1', 'wrch ch18 1', 'wrch ch19 1', 'wrch ch20 1', 'wrch ch22 1')


def read(path):
    return path.read_text(encoding='utf-8').replace('\r\n', '\n')


def run(args, env=None, timeout=60):
    """A run that does not end in time is a failure with the reason 'timeout'."""
    try:
        return subprocess.run(args, capture_output=True, text=True, timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(args, 124, '', 'FAIL timeout after %d s\n' % timeout)


def function(text, head):
    """Text of the function that starts at the line `head`. Braces inside
    comments and literals do not count."""
    start = text.index(head)
    mask = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
                  lambda m: ' ' * len(m.group(0)), text[start:], flags=re.S)
    depth = 0
    for at, ch in enumerate(mask):
        if ch == '{':
            depth += 1
        elif ch == '}' and depth:
            depth -= 1
            if not depth:
                return text[start:start + at + 1]
    raise SystemExit('FAIL source: unclosed function ' + head)


def cut_block(fn):
    """The old path: the parameter writes go through mfc_channel_write."""
    at = fn.index(BLOCK_START)
    return fn[:at] + fn[at + fn[at:].index(BLOCK_END) + len(BLOCK_END):]


def move_block_first(fn):
    """The latch runs before the channel history counts the write. The value
    moves up with the latch, so this mutant compiles."""
    found = [l for l in fn.split('\n') if l.startswith('    uint32_t v = value._u32[0];')]
    if len(found) != 1:
        raise SystemExit('FAIL source: one declaration of the channel value')
    declare = found[0] + '\n'
    at = fn.index(BLOCK_START)
    end = at + fn[at:].index(BLOCK_END) + len(BLOCK_END)
    block, rest = fn[at:end], fn[:at] + fn[end:]
    rest = rest.replace(declare, '', 1)
    body = rest.index('{\n') + 2
    return rest[:body] + declare + block + rest[body:]


# Each changes spu_wrch_channel; the fixture must fail on every one.
MUTANTS = [
    ('lookup-kept', cut_block),
    ('tag-mask-dropped', lambda f: f.replace('ctx->mfc_tag = v & 0x1F;', 'ctx->mfc_tag = v;')),
    ('store-dropped', lambda f: f.replace(
        'case MFC_Size:      ctx->mfc_size = v;       return;', 'case MFC_Size:      return;')),
    ('command-latched', lambda f: f.replace(
        '    case MFC_WrTagMask: ctx->mfc_tag_mask = v;   return;\n    default: break;',
        '    case MFC_WrTagMask: ctx->mfc_tag_mask = v;   return;\n    case MFC_Cmd:       return;\n    default: break;')),
    ('history-skipped', move_block_first),
]


def source_checks(fn, dma):
    for channel, field in PARAMETERS:
        latch = re.search(r'case ' + channel + r':\n\s+spu->' + field + r' = ([^;]+);', dma)
        if not latch:
            raise SystemExit('FAIL source: mfc_channel_write has no store for ' + channel)
        store = 'ctx->' + field + ' = ' + latch.group(1).replace('value', 'v') + ';'
        if fn.count('case ' + channel + ':') != 1 or store not in fn:
            raise SystemExit('FAIL source: the channel write does not latch ' + channel +
                             ' as mfc_channel_write does (' + store + ')')
    if fn.count(BLOCK_START) != 1 or fn[fn.index(BLOCK_START):].count(BLOCK_END) != 1:
        raise SystemExit('FAIL source: the latch block is not one block')
    if not fn.index('[chw]') < fn.index(BLOCK_START) < fn.index('if (channel_is_mfc(channel)) {'):
        raise SystemExit('FAIL source: the latch block must follow the channel history and '
                         'precede the engine path')


def first_errors(text):
    """The first compiler errors, or the last lines of a link failure."""
    lines = [l for l in text.splitlines() if l.strip()]
    hits = [l for l in lines if 'error' in l or 'undefined' in l or 'referenced' in l]
    return '\n'.join(l[:300] for l in (hits[:8] if len(hits) > 1 else lines[-10:]))

def build_run(root, name, production, cc):
    """Build and run one variant. The state is 'pass', 'fail' (the fixture
    reports a failed case) or 'build' (the variant does not compile)."""
    d = root / name
    d.mkdir()
    src, exe = d / 'check.c', d / ('check.exe' if os.name == 'nt' else 'check')
    src.write_text(FIXTURE.read_text(encoding='utf-8').replace('@PRODUCTION@', production),
                   encoding='utf-8')
    cmd = [cc, '-std=gnu17', '-O2', '-I', str(ROOT / 'include'), '-I', str(SPU), '-I', str(PLATFORM),
           str(src), str(PLATFORM / 'win32_compat.c'), '-o', str(exe)]
    if os.name != 'nt':
        cmd.insert(1, '-pthread')
    build = run(cmd, timeout=180)
    if build.returncode:
        return 'build', 'build failed: ' + first_errors(build.stderr + build.stdout)
    clean = {k: v for k, v in os.environ.items() if not k.startswith('SPU_')}
    plain = run([str(exe)], env=clean)
    hist = run([str(exe), '--hist'], env={**clean, 'SPU_CHHIST': '6'})
    fails = [l for l in plain.stderr.splitlines() if l.startswith('FAIL')]
    if plain.returncode:
        fails.append('exit ' + str(plain.returncode))
    # SPU_CHHIST=6 prints the history at the sixth write.
    lines = [' '.join(l.split()) for l in hist.stderr.splitlines() if l.startswith('   wrch ch')]
    if sorted(lines) != sorted(HISTORY):
        fails.append('channel history: ' + repr(lines))
    return ('pass' if not fails else 'fail'), '; '.join(fails) or plain.stdout[-200:]


def main():
    cc = shutil.which(os.environ.get('CC', 'clang'))
    if not cc:
        raise SystemExit('FAIL: no C compiler')
    channels, dma = read(SPU / 'spu_channels.c'), read(SPU / 'spu_dma.h')
    head, fast, wrch = (function(channels, h) for h in HEADS)
    production = head + '\n\n' + fast + '\n\n' + wrch
    source_checks(wrch, dma)
    print('PASS source: six latches equal mfc_channel_write, after the history, before the engine')
    ok = True
    with tempfile.TemporaryDirectory() as tmp:
        state, text = build_run(Path(tmp), 'current', production, cc)
        ok = state == 'pass'
        print(state.upper() + ' current: ' + text[:700])
        for name, mutate in MUTANTS:
            changed = mutate(wrch)
            if changed == wrch:
                print(f'FAIL mutant {name}: anchor not found')
                ok = False
                continue
            # A mutant is rejected when the fixture fails, not when it does not compile.
            state, text = build_run(Path(tmp), name,
                                    head + '\n\n' + fast + '\n\n' + changed, cc)
            caught = state == 'fail'
            print(f"{'mutant' if caught else 'FAIL mutant'} {name} "
                  f"{'caught' if caught else state}: {text[:300]}")
            ok = ok and caught
    if not ok:
        raise SystemExit(1)
    print('PASS: MFC register writes and', len(MUTANTS), 'mutants rejected')


if __name__ == '__main__':
    main()
