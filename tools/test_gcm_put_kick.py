"""Check the real GCM kick event and the FIFO wait decision."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: the mapping fixture requires POSIX linking')
    raise SystemExit(0)

with tempfile.TemporaryDirectory(prefix='gcm-put-kick-') as tmp:
    binary = Path(tmp) / 'test'
    linker = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections', '-pthread', '-lm']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-D_GNU_SOURCE', '-O1', '-UNDEBUG',
                    '-ffunction-sections', '-fdata-sections', '-I' + str(root / 'include'),
                    str(root / 'tests/test_gcm_put_kick.c'), str(root / 'runtime/memory/guest_read_sync.c'),
                    str(root / 'runtime/platform/win32_compat.c'), *linker, '-o', str(binary)], check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('GCM_', 'A2O_'))}
    for value in (None, '0', '1', '10'):
        if value is not None:
            env['GCM_PUT_KICK'] = value
        subprocess.run([str(binary), 'on' if value == '1' else 'off'], env=env, check=True, timeout=10)
    print('PASS: GCM submit event, startup, parked GET, held flip and reuse in four modes')
