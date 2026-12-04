"""Exercise reflected indexed raw table buffers through native slot 86 on D3D12."""

import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from native_direct_container_check import pack, patched_pixel, signature, words
from startup_stream_draw_check import vop1, vop2


def indexed_use(root):
    # Buffer, descriptor table, offset 0, lower bound 0, stride 16, four descriptor dwords.
    return (0x300, 0, 0, 16, 4 | root << 16)


def mesh_stage(sample=False):
    record = 112
    io = record + 84
    body = bytearray(io + 0x450)
    struct.pack_into('<Q', body, 0, 6)
    for offset in (8, 16, 24, 32, 40, 48, 96):
        struct.pack_into('<Q', body, offset, 0xDEADBEEFDEADBEEF)
    struct.pack_into('<Q', body, 72, record)
    struct.pack_into('<HHH', body, io + 0x448, 64, 3, 1)
    body[io + 0x44f] = 2
    # Mesh user data begins at s8. The table occupies s16 and its high dword is synthesized.
    struct.pack_into('<Q', body, record + 40, len(body))
    inputs = [(3, 0, 1, 0, 8)]
    if sample:
        # Root constants in s21 select the texture. The resource and sampler
        # heaps start at s23 and s44.
        inputs += [(0, 0, 1, 0, 13 | 2 << 8), (5, 0, 1, 0, 15), (6, 0, 1, 0, 36)]
    struct.pack_into('<I', body, record + 56, len(inputs))
    for item in inputs:
        body.extend(words(*item))
    struct.pack_into('<Q', body, record + 48, len(body))
    struct.pack_into('<I', body, record + 60, 1)
    body.extend(words(*indexed_use(0)))
    code = [
        0xbefc03ff, 0x1003, 0xbf900009,      # GS_ALLOC_REQ for a triangle with three vertices.
        0xd7650000, 0x100c1,                 # v0 = v_mbcnt_lo_u32_b32(-1, 0), the vertex lane.
        0xbe910380, 0xf4080808, 0xfa000000,   # s17 = 0; s_load_dwordx4 s[32:35], s[16:17], 0
        0xbf8c0000, vop1(1, 1, 132),         # Wait for the descriptor; v1 = 4 (byte offset).
        0xe0303000, 0x80080200,               # buffer_load_dword v2, v[0:1], s[32:35], 0 idxen offen
        0xe0303004, 0x80080300,               # buffer_load_dword v3, v[0:1], s[32:35], 0 idxen offen offset:4
        0xbf8c0000,
    ]
    if sample:
        code += [
            0xbe9e0317, 0xbe9f0380,             # Copy the resource heap pointer to s[30:31].
            0x8715ff15, 31, 0x8f148515,         # s20 = (s21 & 31) * 32.
            0xf40c080f, 0x28000000,             # Load the Texture2D descriptor into s[32:39].
            0xbead0380, 0xf4080c16, 0xfa000410, # Load sampler slot 65 into s[48:51].
            0xbf8c0000, vop1(1, 8, 244), vop1(1, 9, 240),  # Sample at (2, 0.5).
            0xf09c0708, 0x81880a08,             # image_sample_lz, D16 RGB, v[10:11] <- v[8:9].
            0xbf8c0000, vop1(0x0b, 12, 266),  # Expand the red half to f32.
            vop2(8, 2, 268, 2), vop2(8, 3, 268, 3),  # Multiply X and Y by red.
        ]
    code += [
        vop1(1, 4, 128), vop1(1, 5, 242),
        0xf80008cf, 0x05040302,               # POS0 = (record.x, record.y, 0, 1)
        vop1(1, 6, 255), 0x200400, 0xf8000941, 0x80808006, 0xbf810000,
    ]
    code = words(*code)
    struct.pack_into('<QQ', body, record, len(body), len(code))
    return pack(body + code, ((b'OSG1', signature(b'SV_Position', 1)),), program_version=(13 << 16) | 0x65)


def pixel_stage():
    code = [
        0xbe810380, 0xf4080200, 0xfa000000,  # s1 = 0; s_load_dwordx4 s[8:11], s[0:1], 0
        0xbf8c0000, vop1(1, 0, 129), vop1(1, 1, 140),  # v0 = record 1; v1 = byte offset 12
        0xe0303000, 0x80020200,             # buffer_load_dword v2, v[0:1], s[8:11], 0 idxen offen
        0xbf8c0000, vop1(1, 0, 128), vop1(1, 1, 242),
    ]
    return patched_pixel(len(code), code, root_inputs=[(3, 0, 1, 0, 1 << 8)], uses=[indexed_use(1)],
                         export=(0xf800180f, 0x01000200))


def pixel_volume_stage():
    code = [
        0xbe810380, 0xf40c0200, 0xfa000000,  # Load the fixed image descriptor into s[8:15].
        0xbf8c0000, vop1(1, 0, 128), vop1(1, 1, 128), vop1(1, 2, 129),
        0xf0000f10, 0x00020400,              # Load RGBA at (0, 0, 1) from a Texture3D.
        0xbf8c0000,
    ]
    return patched_pixel(len(code), code, root_inputs=[(3, 0, 1, 0, 1 << 8)],
                         export=(0xf800180f, 0x07060504))


def check(work, consumer, sdk, adapter):
    (work / 'source.ms.dxbc').write_bytes(mesh_stage())
    (work / 'source.ps.dxbc').write_bytes(pixel_stage())
    env = dict(os.environ, X2W_MESH86_FIXTURE_DIR=str(work), X2W_SHADER_CACHE=str(work),
               X2W_NATIVE_SHADERS=sdk, X2W_NATIVE_SHADERS_ONLY='1', X2W_NATIVE_MESH86='1',
               X2W_D3D12_TRACE_DIRECT_MESH='1', X2W_D3D12_DEFER_ADDRESS_SRV='0')
    for case, stage, stride, reason in (
        ('native', None, 16, None),
        ('token', None, 16, None),
        ('address-refresh', None, 16, None),
        ('address-heap-reference', None, 16, None),
        ('address-vtable-copy', None, 16, None),
        ('address-hdr', None, 16, None),
        ('address-typeless', None, 16, None),
        ('address-overlap', 'mesh', 0, 'an address-only material SRV overlaps a live resource'),
        ('mesh-stride', 'mesh', 24, 'indexed raw SRV record stride mismatch'),
        ('pixel-stride', 'pixel', 24, 'indexed raw SRV record stride mismatch'),
        ('raw', 'pixel', 0, 'indexed raw SRV record stride mismatch'),
        ('unbacked', 'pixel', 0, 'an input is in title memory outside any placed buffer'),
    ):
        case_env = dict(env, X2W_D3D12_BUDGET='1', X2W_D3D12_INLINE_DESCRIPTORS='1',
                        X2W_D3D12_VIEW_CONTENT_TOKENS='1') if case.startswith('address-') else env
        if case == 'address-vtable-copy':
            case_env['X2W_D3D12_INLINE_DESCRIPTORS'] = '0'
        run = subprocess.run([consumer, adapter, 'mesh86-indexed-raw', case], env=case_env,
                             capture_output=True, text=True, timeout=30)
        print(run.stdout, end='')
        if run.returncode == 77:
            return 77
        assert run.returncode == 0, run.stderr
        pipeline = re.search(r'x2w-mesh86 native ([0-9a-f]{16}): PSO created, MS SRVs=1 PS SRVs=1', run.stderr)
        assert pipeline, run.stderr
        if case == 'native':
            env['X2W_D3D12_MESH_ARGUMENT_TRACE_KEY'] = f'1,{pipeline[1]}'
        elif not case.startswith('address-'):
            outcome = 'refused' if reason else 'recorded'
            arguments = (r'gpu=0x0 gpu_offset=0' if reason
                         else r'gpu=0x[1-9a-f][0-9a-f]* gpu_offset=4')
            coverage = re.search(rf'x2w-mesh-indirect coverage mesh86={pipeline[1]} .*'
                                 rf'recording=[1-9]\d* .* offset=4 {arguments} count=1 '
                                 rf'outcome={outcome} reason=([^\r\n]+)', run.stderr)
            assert coverage, run.stderr
        marker = 'x2w-mesh-direct recorded' if case.startswith('address-') else 'DispatchMesh recorded through ExecuteIndirect'
        forwarded = marker in run.stderr
        if reason:
            assert f'{case}: 0/8 non-clear pixels' in run.stdout, run.stdout
            assert re.search(rf'material refused .*stage={stage} srv=t0 .*needed=16 .*stride={stride} '
                             rf'.*reason={re.escape(reason)}$', run.stderr, re.MULTILINE), run.stderr
            assert not forwarded, run.stderr
            print(f'{case}: {stage} SRV refused: {reason}')
        else:
            assert f'{case}: 8/8 non-clear pixels' in run.stdout, run.stdout
            assert forwarded and 'bound live resources, physical_views=2' in run.stderr, run.stderr
            if case.startswith('address-'):
                assert run.stderr.count('x2w-mesh86 address SRV snapshot') == 2, run.stderr
        if case.startswith('address-'):
            eager = 'slot70 address SRV upload mode=window objects=1 payloadBytes=65536 committedBytes=65536'
            assert eager in run.stderr, run.stderr
            deferred = subprocess.run(
                run.args, env=dict(case_env, X2W_D3D12_DEFER_ADDRESS_SRV='1'),
                capture_output=True, text=True, timeout=30)
            assert deferred.returncode == 0, deferred.stderr
            assert 'slot70 address SRV deferred objects=1 logicalBytes=65536' in deferred.stderr, deferred.stderr
            assert 'slot70 address SRV upload mode=' not in deferred.stderr, deferred.stderr
            assert 'D3D12 warnings/errors: 0' in deferred.stdout, deferred.stdout
            if reason:
                assert f'{case}: 0/8 non-clear pixels' in deferred.stdout, deferred.stdout
                assert reason in deferred.stderr and marker not in deferred.stderr, deferred.stderr
            else:
                assert f'{case}: 8/8 non-clear pixels' in deferred.stdout, deferred.stdout
                assert deferred.stderr.count('x2w-mesh86 address SRV snapshot') == 2, deferred.stderr
                assert marker in deferred.stderr, deferred.stderr
            print(f'{case}: lazy slot 70 saved one 65536-byte eager upload and preserved the draw outcome')
        if case in ('native', 'address-refresh', 'address-hdr', 'address-typeless'):
            format_id = {'address-hdr': 10, 'address-typeless': 27}.get(case, 28)
            color_keys = f'1,{pipeline[1]}' if case == 'address-hdr' else pipeline[1]
            probe = subprocess.run(
                [consumer, adapter, 'mesh86-indexed-raw', case],
                env=dict(case_env, X2W_D3D12_MESH_COLOR_KEY=color_keys,
                         X2W_D3D12_DEFER_ADDRESS_SRV='1' if case == 'address-hdr' else '0'),
                capture_output=True, text=True, timeout=30)
            assert probe.returncode == 0, probe.stderr
            assert 'D3D12 warnings/errors: 0' in probe.stdout, probe.stdout
            samples = re.findall(rf'x2w-mesh-color mesh86={pipeline[1]} frame=\d+ target=\w+ '
                                 rf'format={format_id} size=4x2 count=1 changed_texels=8 rgb_changed=8', probe.stderr)
            assert len(samples) == 1, probe.stderr
            print(samples[0])
    (work / 'source.ps.dxbc').write_bytes(pixel_volume_stage())
    for case, painted in (('volume-unorm', 8), ('volume-float', 8), ('volume-wrong-view', 0)):
        run = subprocess.run([consumer, adapter, 'mesh86-indexed-raw', case], env=env,
                             capture_output=True, text=True, timeout=30)
        print(run.stdout, end='')
        if run.returncode == 77:
            assert painted and 'lacks typed UAV stores' in run.stdout, run.stderr
            continue
        assert run.returncode == 0, run.stderr
        assert f'{case}: {painted}/8 non-clear pixels' in run.stdout, run.stdout
        assert 'D3D12 warnings/errors: 0' in run.stdout, run.stdout
        if painted:
            assert 'DispatchMesh recorded through ExecuteIndirect' in run.stderr, run.stderr
        else:
            assert 'material texture view dimension differs from the shader' in run.stderr, run.stderr
    (work / 'source.ps.dxbc').write_bytes(pixel_stage())
    (work / 'source.ms.dxbc').write_bytes(mesh_stage(sample=True))
    env.pop('X2W_D3D12_MESH_ARGUMENT_TRACE_KEY', None)
    for case, painted, diagnostic in (('texture-sample', 8, '1'), ('texture-zero', 0, '1'),
                                     ('texture-border', 0, '1'), ('texture-rewrite', 0, 'full'),
                                     ('texture-rewrite', 0, '1')):
        run = subprocess.run([consumer, adapter, 'mesh86-indexed-raw', case],
                             env=dict(env, X2W_DIAG_RAW_HEAP_SYNC=diagnostic, X2W_D3D12_VIEW_CONTENT_TOKENS='1'),
                             capture_output=True, text=True, timeout=30)
        print(run.stdout, end='')
        assert run.returncode == 0, run.stderr
        pipeline = re.search(r'x2w-mesh86 native ([0-9a-f]{16}): PSO created, MS SRVs=1 PS SRVs=1', run.stderr)
        assert pipeline, run.stderr
        assert re.search(rf'x2w-mesh86 native {pipeline[1]}: bound live resources, physical_views=\d+ sampler_heap=1',
                         run.stderr), run.stderr
        assert 'x2w-mesh-direct recorded' in run.stderr and 'x2w-mesh-direct submitted' in run.stderr, run.stderr
        assert f'{case}: {painted}/8 non-clear pixels' in run.stdout, run.stdout
        if case == 'texture-rewrite':
            assert 'texture-rewrite: 8/8 frozen pixels remain green' in run.stdout, run.stdout
            copied = re.findall(r'create_fill_ms=[\d.]+ copied_srvs=(\d+)', run.stderr)
            assert any(int(count) for count in copied) or 'reused immutable descriptor heap' in run.stderr, run.stderr
            print(f'Mesh86 descriptor copies from the preceding draw: {list(map(int, copied))}')
            rows = re.findall(r'x2w-mesh86 heap sync: (\w+) scanned=(\d+) compared=(\d+) project-ns=(\d+)', run.stderr)
            assert len(rows) == 3 and run.stderr.count('x2w-mesh-direct recorded') == 3, run.stderr
            mode = 'full' if diagnostic == 'full' else 'compare'
            counts = [65536] * 3 if mode == 'full' else [65536, 0, 256]
            assert [row[0] for row in rows] == [mode] * 3 and [int(row[1]) for row in rows] == counts, run.stderr
            print(f'Mesh86 image projection {mode}: slots {counts}; unchanged draw {int(rows[1][3]) / 1000:.1f} us')
    return 0


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='mesh86-indexed-raw-', dir=Path.cwd()) as temp:
        sys.exit(check(Path(temp), *sys.argv[1:]))
