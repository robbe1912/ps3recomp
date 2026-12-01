"""Authored pitched B8 target through the production seeding spans, a D3D12 WARP upload under the debug layer, and the production readback."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CASES = 7  # two round trips plus five seed gates; the eighth PASS line closes the run


def extract(source):
    """Verbatim production spans of off_rt_get and its two helpers. The device, the
    upload buffer, the guards, the sentinel clear and the readback copy stay authored."""
    fmt = re.search(r'^static DXGI_FORMAT rsx_surface_dxgi\(u32 fmt\)\n\{.*?^\}', source, re.M | re.S)
    transition = re.search(r'^static void off_rt_transition\(int slot, D3D12_RESOURCE_STATES to\)\n\{.*?^\}', source, re.M | re.S)
    fn = source.find('static int off_rt_get(u32 off, u32 w, u32 h, u32 rsx_fmt, u32 seed_address, u32 seed_pitch)')
    target_start = source.find('OffRT* r = &s_d3d.off_rt[slot];\n    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;', fn)
    target_end = source.find('r->used = 1;', target_start)
    layout_start = source.find('u32 bpp = (want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u :', target_end)
    layout_end = source.find('if (vm_base && src != 0xFFFFFFFFu) {', layout_start)
    packing_start = source.find('const u8* sp = vm_base + src;', layout_end)
    packing_end = source.find('r->up->lpVtbl->Unmap(r->up, 0, NULL);', packing_start)
    copy_end_text = 's_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);'
    copy_start = source.find('D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};', packing_end)
    copy_end = source.find(copy_end_text, copy_start)
    barrier_end_text = 'r->st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;'
    barrier_start = source.find('D3D12_RESOURCE_BARRIER b = {0};', copy_end)
    barrier_end = source.find(barrier_end_text, barrier_start)
    bounds = (fn, target_start, target_end, layout_start, layout_end, packing_start, packing_end, copy_start, copy_end, barrier_start, barrier_end)
    if not fmt or not transition or not 0 <= fn or not all(a < b for a, b in zip(bounds, bounds[1:])):
        raise RuntimeError('Cannot extract production B8 seeding spans from rsx_d3d12_backend.c')
    target_end += len('r->used = 1;')
    copy_end += len(copy_end_text)
    barrier_end += len(barrier_end_text)
    if not (fmt.end() <= fn and barrier_end <= transition.start()):
        raise RuntimeError('off_rt_get no longer sits between its format and transition helpers')
    # The authored adapters stand in for exactly these production lines.
    authored_upload = source[layout_end:packing_start]
    if 'bd.Width = (u64)pitch * h;' not in authored_upload or 'Map(r->up, 0, &nr, &mp)' not in authored_upload:
        raise RuntimeError('off_rt_get no longer maps pitch*h upload rows as mp')
    if source[packing_end:copy_start].strip() != 'r->up->lpVtbl->Unmap(r->up, 0, NULL);':
        raise RuntimeError('off_rt_get no longer unmaps the upload rows before its copy')
    # The promotion must run whether or not the upload branch ran: the copy ends the
    # three nested upload blocks and one new block holds the barrier.
    between = source[copy_end:barrier_start]
    if between.count('}') != 3 or between.count('{') != 1 or between.strip('{} \t\r\n'):
        raise RuntimeError('off_rt_get no longer promotes the target outside its upload branch')
    return {'PRODUCTION_FORMAT': fmt.group(),
            'PRODUCTION_TARGET': source[target_start:target_end].rstrip() + '\n',
            'PRODUCTION_LAYOUT': source[layout_start:layout_end].rstrip() + '\n',
            'PRODUCTION_PACKING': source[packing_start:packing_end].rstrip() + '\n',
            'PRODUCTION_COPY': source[copy_start:copy_end].rstrip() + '\n',
            'PRODUCTION_BARRIER': source[barrier_start:barrier_end].rstrip() + '\n',
            'PRODUCTION_TRANSITION': transition.group()}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cc', default=os.environ.get('CC', 'clang' if os.name == 'nt' else 'cc'))
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('the D3D12 WARP fixture needs Windows; register this check for Windows only')
    spans = extract((ROOT / 'libs/video/rsx_d3d12_backend.c').read_text(encoding='utf-8'))
    body = (ROOT / 'tests/rsx_b8_gpu_fixture.c.in').read_text(encoding='utf-8')
    for name, text in spans.items():
        if '@' + name + '@' not in body:
            raise RuntimeError('fixture template lacks @' + name + '@')
        body = body.replace('@' + name + '@', text)
    if '@PRODUCTION_' in body:
        raise RuntimeError('fixture template carries an unknown production placeholder')
    with tempfile.TemporaryDirectory(prefix='b8-gpu-') as directory:
        out = Path(directory)
        src = out / 'rsx_b8_gpu.c'
        exe = out / 'rsx_b8_gpu.exe'
        src.write_text(body, encoding='utf-8')
        includes = [str(ROOT / 'include'), str(ROOT / 'libs/video')]
        if Path(args.cc).name.lower() in ('clang-cl', 'clang-cl.exe', 'cl', 'cl.exe'):
            command = [args.cc, '/nologo', '/std:c17', *['/I' + path for path in includes], str(src),
                       '/Fe' + str(exe), '/Fo' + str(out / 'fixture.obj'), '/link', 'd3d12.lib', 'dxgi.lib', 'dxguid.lib']
        else:
            command = [args.cc, '-std=gnu17', *['-I' + path for path in includes], str(src), '-o', str(exe),
                       '-ld3d12', '-ldxgi', '-ldxguid']
        built = subprocess.run(command, capture_output=True, text=True, errors='replace', timeout=180)
        if built.returncode:
            raise RuntimeError('fixture did not compile: ' + built.stdout + built.stderr)
        # Controls first: the authored reference must pass (round trip and seed gates), the
        # four-byte model and the wrong-state copy must be exposed; production must pass.
        for variant, label in (('reference-b8', None), ('argb4', 'FAIL four-byte initialization'),
                               ('validation-control', 'FAIL D3D12 validation'), ('production', None)):
            result = subprocess.run([str(exe), variant], capture_output=True, text=True, errors='replace', timeout=120)
            print(result.stderr, end='', file=sys.stderr)
            passes = [line for line in result.stdout.splitlines() if line.startswith('PASS ')]
            if label is not None:
                labels = [line for line in result.stderr.splitlines() if line.startswith(label)]
                if result.returncode == 0 or not labels:
                    raise RuntimeError(variant + ' control did not expose ' + label + ' (exit ' + hex(result.returncode & 0xffffffff) + '): ' + result.stdout + result.stderr)
                print(variant + ': expected exposure -- ' + labels[0])
            elif (result.returncode or len(passes) != CASES + 1 or any('validation_errors=0' not in line for line in passes[:CASES])
                  or 'live_objects=0' not in passes[-1]):
                raise RuntimeError(variant + ' B8 GPU round trip failed (exit ' + hex(result.returncode & 0xffffffff) + '): ' + result.stdout + result.stderr)
            else:
                for line in passes:
                    print(line)
    print('PASS production B8 seeding spans survive a D3D12 WARP upload and readback; reference, four-byte control, seed gates and validation control behave')


if __name__ == '__main__':
    main()
