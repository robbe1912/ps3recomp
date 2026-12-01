"""Authored pitched B8 target through the production seeding seam and the production readback."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

def extract(source):
    """Verbatim production spans. The D3D12 upload plumbing between layout and packing stays out."""
    fmt = re.search(r'^static DXGI_FORMAT rsx_surface_dxgi\(u32 fmt\)\n\{.*?^\}', source, re.M | re.S)
    layout_start = source.find('u32 bpp = (want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u :')
    layout_end = source.find('if (vm_base && src != 0xFFFFFFFFu) {', layout_start)
    packing_start = source.find('const u8* sp = vm_base + src;', layout_end)
    packing_end = source.find('r->up->lpVtbl->Unmap(r->up, 0, NULL);', packing_start)
    if not fmt or not 0 <= layout_start < layout_end < packing_start < packing_end:
        raise RuntimeError('Cannot extract production B8 seeding seam from rsx_d3d12_backend.c')
    return {'PRODUCTION_FORMAT': fmt.group(),
            'PRODUCTION_LAYOUT': source[layout_start:layout_end].rstrip() + '\n',
            'PRODUCTION_PACKING': source[packing_start:packing_end].rstrip() + '\n'}

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cc', default=os.environ.get('CC', 'clang' if os.name == 'nt' else 'cc'))
    args = parser.parse_args()
    spans = extract((ROOT / 'libs/video/rsx_d3d12_backend.c').read_text(encoding='utf-8'))
    template = (ROOT / 'tests/rsx_b8_init_roundtrip_fixture.c.in').read_text(encoding='utf-8')
    body = template
    for name, text in spans.items():
        if '@' + name + '@' not in body:
            raise RuntimeError('fixture template lacks @' + name + '@')
        body = body.replace('@' + name + '@', text)
    with tempfile.TemporaryDirectory(prefix='b8-init-roundtrip-') as directory:
        out = Path(directory)
        src = out / 'rsx_b8_init_roundtrip.c'
        exe = out / ('rsx_b8_init_roundtrip' + ('.exe' if os.name == 'nt' else ''))
        src.write_text(body, encoding='utf-8')
        if Path(args.cc).name.lower() in ('clang-cl', 'clang-cl.exe', 'cl', 'cl.exe'):
            command = [args.cc, '/nologo', '/std:c11', '/I' + str(ROOT / 'include'), '/I' + str(ROOT / 'libs/video'), str(src), '/Fe' + str(exe), '/Fo' + str(out / 'fixture.obj')]
        else:
            command = [args.cc, '-std=gnu11', '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'libs/video'), str(src), '-o', str(exe)]
        built = subprocess.run(command, capture_output=True, text=True, errors='replace', timeout=120)
        if built.returncode:
            raise RuntimeError('fixture did not compile: ' + built.stdout + built.stderr)
        # Controls first: the authored reference must pass (round trip and seed gate), the four-byte model must be exposed; production must pass.
        for variant, exposed in (('reference-b8', False), ('argb4', True), ('production', False)):
            result = subprocess.run([str(exe), variant], capture_output=True, text=True, errors='replace', timeout=20)
            label = [line for line in result.stderr.splitlines() if line.startswith('FAIL four-byte initialization')]
            if exposed:
                if result.returncode == 0 or not label:
                    raise RuntimeError(variant + ' control did not expose four-byte initialization (exit ' + hex(result.returncode & 0xffffffff) + '): ' + result.stdout + result.stderr)
                print(variant + ': expected exposure -- ' + label[0])
            elif result.returncode or 'PASS ' not in result.stdout:
                raise RuntimeError(variant + ' B8 seeding round trip failed (exit ' + hex(result.returncode & 0xffffffff) + '): ' + result.stdout + result.stderr)
            else:
                print(result.stdout.strip())
    print('PASS production B8 seeding seam survives initialization and readback; reference, four-byte control and seed gate behave')

if __name__ == '__main__':
    main()
