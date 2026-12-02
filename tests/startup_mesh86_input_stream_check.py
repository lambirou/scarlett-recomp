"""A source-built PS-less slot 86 mesh reads a descriptor-table input buffer.

The guest root has one mesh-visible SRV table. The fixture writes a raw AMD V#
into its first descriptor and dispatches a source-built mesh stage that reads
two DWORDs. The positive descriptor must bind and write depth 0.5. An empty
view (NUM_RECORDS zero, base nonzero) is a null input: the bind succeeds and
the shader reads zeros, leaving depth at 1.0. A descriptor whose base is not
backed by a placed or committed buffer must refuse with the named reason.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'tools' / 'startup'))

import mesh86_cache
from startup_indirect_mesh_cache_check import source_envelope


def run_fixture(fixture, backend, work, ready, mode):
    environment = dict(os.environ, X2W_MESH86_FIXTURE_DIR=str(work), X2W_SHADER_CACHE=str(work),
                       X2W_MESH86_FIXTURE_DEPTH='1', X2W_MESH86_FIXTURE_INPUT_STREAM=mode)
    for name in ('X2W_MESH86_FIXTURE_READY', 'X2W_NATIVE_MESH86', 'X2W_NATIVE_SHADERS',
                 'X2W_NATIVE_SHADERS_ONLY', 'X2W_MESH86_FIXTURE_DEPTH_PIXEL'):
        environment.pop(name, None)
    if ready:
        environment['X2W_MESH86_FIXTURE_READY'] = '1'
    else:
        environment['X2W_MESH86_FIXTURE_CREATE_ONLY'] = '1'
    result = subprocess.run([str(fixture), backend, 'mesh'], env=environment, capture_output=True,
                            text=True, errors='replace', timeout=120)
    return result.returncode, result.stdout + result.stderr


def wait_for_request(work):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        requests = list(work.glob('req_*.m86'))
        if requests:
            return requests
        time.sleep(0.05)
    return []


def main():
    if len(sys.argv) != 4:
        sys.exit('usage: startup_mesh86_input_stream_check.py DXC FIXTURE warp|hardware')
    dxc, fixture, backend = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
    if not dxc.is_file() or not fixture.is_file():
        sys.exit('DXC or fixture is missing')
    with tempfile.TemporaryDirectory(prefix='mesh86-input-', dir=Path.cwd()) as directory:
        work = Path(directory)
        (work / 'source.ms.dxbc').write_bytes(source_envelope(13))
        code, output = run_fixture(fixture, backend, work, False, 'positive')
        if code == 77:
            return 77
        if code:
            sys.exit(output)
        requests = wait_for_request(work)
        if len(requests) != 1:
            sys.exit(f'expected one pending slot 86 request, found {[path.name for path in requests]}')
        key = int(requests[0].stem[4:], 16)
        if f'slot86 mesh request {key:016x} pending' not in output:
            sys.exit(f'the first run did not report request {key:016x} pending:\n{output}')

        mesh = work / 'desktop.ms.cso'
        subprocess.run([str(dxc), '-T', 'ms_6_6', '-E', 'mesh', '-Fo', str(mesh),
                        str(HERE / 'startup_indirect_mesh_input_stream.hlsl')],
                       check=True, capture_output=True)
        plan = {'constants': [], 'views': [{'shader_register': 0, 'root_parameter': 0, 'byte_offset': 0,
                                            'required_bytes': 8, 'kind': 0, 'image_dimension': 1}]}
        mesh86_cache.publish(work, key, mesh, None, mesh_srv_dxc=dxc, mesh_srv_plan=plan)
        marker = (work / f'{key:016x}.mesh86.txt').read_text(encoding='ascii')
        if not marker.startswith('x2w-mesh86 6 ') or 'srv 0 0 0 8 0 1' not in marker:
            sys.exit(f'unexpected input-stream marker: {marker!r}')

        code, output = run_fixture(fixture, backend, work, True, 'positive')
        if code == 77:
            return 77
        if code:
            if backend == 'warp' and '0x887a0005' in output:
                print('WARP removed the device after the DispatchMesh record; the baseline '
                      'startup_mesh86_psless_warp shows the same device removal, so this '
                      'adapter cannot prove the input-stream bind. The hardware run covers it.')
                return 77
            sys.exit(output)
        if 'mesh86 input V# base=0x' not in output or 'stride=4 records=4' not in output:
            sys.exit(f'the nonzero input descriptor was not written:\n{output}')
        if 'mesh86 input depth 0x8000' not in output:
            sys.exit(f'the nonzero input buffer did not write depth 0.5:\n{output}')

        code, output = run_fixture(fixture, backend, work, True, 'zero')
        if code == 77:
            return 77
        if code:
            sys.exit(output)
        if 'mesh86 input depth 0xffff' not in output:
            sys.exit(f'a zero-record view did not read zeros:\n{output}')
        if 'x2w-mesh86 empty input buffer' not in output:
            sys.exit(f'the empty view was not logged with its guest table record:\n{output}')

        environment = dict(os.environ, X2W_D3D12_TRACE_DIRECT_MESH='1')
        old = os.environ.copy()
        os.environ.update(environment)
        try:
            code, output = run_fixture(fixture, backend, work, True, 'unmapped')
        finally:
            os.environ.clear()
            os.environ.update(old)
        if code == 77:
            return 77
        if code:
            sys.exit(output)
        if 'an input is in title memory outside any placed buffer' not in output:
            sys.exit(f'the unmapped descriptor did not report its named refusal:\n{output}')

        print(f'{key:016x}: nonzero input buffer wrote depth 0.5; zero records and an unmapped base behaved')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
