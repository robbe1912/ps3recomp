#!/usr/bin/env python3
"""--patches replaces instruction words after a check of the original word."""
import importlib.util
import json
from pathlib import Path
from types import SimpleNamespace
import subprocess
import sys
import tempfile

# li r6,0 ; li r8,2 ; nop ; blr
CODE = bytes.fromhex('38c0000039000002600000004e800020')
GOOD = [dict(address='0x10000', expect='0x38c00000', word='0x38c00001', name='step mode'),
        dict(address='0x10004', expect='0x39000002', word='0x39000001', name='fixed step')]
WRONG = {
    'other build': [dict(GOOD[0], expect='0x38c00001')],
    'outside the image': [dict(GOOD[0], address='0x20000')],
    'unaligned address': [dict(GOOD[0], address='0x10002')],
    'two entries for one address': GOOD + [dict(GOOD[1])],
    'no entry': [],
    'not a list': {'address': '0x10000'},
    'word too large': [dict(GOOD[0], word='0x138c00001')],
}


def lift(root, with_patches):
    command = [sys.executable, str(Path(__file__).with_name('ppu_lifter.py')),
               str(root / 'code.bin'), '--raw', '--base', '0x10000',
               '--functions', str(root / 'functions.json'), '--jobs', '1',
               '--source-name', 'module.c', '--output', str(root / 'out'), '--single-file']
    if with_patches:
        command += ['--patches', str(root / 'patches.json')]
    return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def lift_without_comment():
    """A caller that builds its instructions without a comment attribute is valid."""
    spec = importlib.util.spec_from_file_location(
        'ppu_lifter', Path(__file__).with_name('ppu_lifter.py'))
    lifter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lifter)
    insns = [SimpleNamespace(addr=0x10000, mnemonic='li', operands='r6, 0', raw=0x38C00000),
             SimpleNamespace(addr=0x10004, mnemonic='blr', operands='', raw=0x4E800020)]
    func = lifter.PPULifter().lift_function(insns, 0x10000, 0x10008)
    text = '\n'.join(func.body_lines)
    assert 'ctx->gpr[6] = (int64_t)(int32_t)(0);' in text, text
    assert '/* patch' not in text, text


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / 'code.bin').write_bytes(CODE)
        (root / 'functions.json').write_text(
            json.dumps([{'start': '0x10000', 'end': '0x10010'}]))
        control = lift(root, False)
        assert control.returncode == 0, control.stderr
        text = (root / 'out' / 'module.c').read_text()
        assert 'ctx->gpr[6] = (int64_t)(int32_t)(0);' in text, text
        assert 'ctx->gpr[8] = (int64_t)(int32_t)(2);' in text, text
        assert '/* patch ' not in text, text
        (root / 'patches.json').write_text(json.dumps(GOOD))
        done = lift(root, True)
        assert done.returncode == 0, done.stderr
        assert 'patches: 2 instruction word(s) replaced' in done.stdout, done.stdout
        text = (root / 'out' / 'module.c').read_text()
        assert 'ctx->gpr[6] = (int64_t)(int32_t)(1);' in text, text
        assert 'ctx->gpr[8] = (int64_t)(int32_t)(1);' in text, text
        assert '/* patch step mode: was 0x38C00000 */' in text, text
        assert '/* patch fixed step: was 0x39000002 */' in text, text
        assert 'ctx->gpr[6] = (int64_t)(int32_t)(0);' not in text, text
        for name, entries in WRONG.items():
            (root / 'patches.json').write_text(json.dumps(entries))
            result = lift(root, True)
            assert result.returncode != 0, name
            assert '--patches' in result.stderr, (name, result.stderr)
        lift_without_comment()
    print('PASS: --patches replaces two words, prints them, and rejects seven wrong lists')
    print('PASS: lift_function takes instructions without a comment attribute')


if __name__ == '__main__':
    main()
