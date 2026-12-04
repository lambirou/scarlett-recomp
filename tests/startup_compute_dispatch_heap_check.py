"""A translated compute program whose input is the resource heap record a root constant indexes (list slot 14).

usage: startup_compute_dispatch_heap_check.py <startup_stream_consumer> <dxc> <warp|hardware>

The consumer creates the program of startup_gfx2hlsl_heap_record_check.py as a device slot 67 pipeline, with a
root signature that indexes the resource heap directly, and records the descriptor heap, the pipeline, the root
signature, three root constants, one table and Dispatch(3, 2, 2). The output descriptor is at table byte 16 as in
startup_compute_dispatch_check.py. The input descriptor is only in heap record 2 (heap byte 64), which the third
root constant indexes; heap bytes 0 and 32 hold the output's descriptor, so a dispatch that ignores the index or
scales it by 16 is refused instead of passing. Three runs share one cache:

1. before translation: the request is published and the Dispatch is refused with "no translation";
2. after gfx2hlsl.py --pending with DXC: the manifest names the heap record and all 320 words equal the
   expectation of case A of startup_gfx2hlsl_compute_check.py (the program computes the same words);
3. dispatch-heap-outside (the constant is 0x07ffffff, a record past the heap): refused with one
   logged reason, every word keeps the sentinel and the input is unchanged.
Exit 77 when the adapter is not available.
"""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

import startup_gfx2hlsl_compute_check as C
import startup_gfx2hlsl_heap_record_check as H
from startup_compute_dispatch_check import dispatch, lines
from startup_compute_request_check import DATA, prepare
from startup_compute_translate_check import state_a
from startup_gfx2hlsl_buffer_store_check import SOP2, sop2
from startup_stream_check import gfx2hlsl as G

OUTSIDE = "a heap record is outside the list's view heap"


def main(consumer, dxc, adapter):
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        cache, env = prepare(directory)
        env.update(X2W_D3D12_LIST_NOOP='1', X2W_D3D12_DEBUG='1')  # guest lists; debug-layer messages go to the log
        if adapter == 'hardware':
            env['X2W_TEST_DISPATCH_HARDWARE'] = '1'
        (directory / 'compute_root').write_bytes(H.root_blob(table_range=True))
        env['X2W_TEST_COMPUTE_ROOT'] = str(directory / 'compute_root')
        assert H.GROUPS == (3, 2, 2) and H.INDEX_WORD == 2, 'the consumer hard-codes the dispatch and the index word'
        (directory / 'program').write_bytes(H.WORDS)
        (directory / 'data').write_bytes(DATA)
        (directory / 'state').write_bytes(state_a(H.GROUP, H.RSRC2))
        untouched, expected = [C.SENTINEL] * C.WORDS, C.expected('A')
        assert expected != untouched

        got, result = dispatch(directory, consumer, env, 'dispatch-heap')
        print(result.stdout, end='')
        assert got == untouched, 'a Dispatch without a translation wrote the output'
        assert len(lines(result, 'Dispatch(3, 2, 2) refused: no translation')) == 1, result.stderr[-3000:]
        published = lines(result, 'x2w-draw compute request')
        assert published and ' published ' in published[0], result.stderr[-3000:]
        key = int(published[0].split()[3], 16)

        out = subprocess.run([sys.executable, '-B', G.__file__, '--pending', cache], check=True, capture_output=True,
                             text=True, env=dict(os.environ, X2W_DXC=dxc)).stdout
        assert f'{key:016x}: ok' in out, out
        assert (cache / f'{key:016x}.txt').read_text() == H.MANIFEST

        got, result = dispatch(directory, consumer, env, 'dispatch-heap')
        wrong = [i for i in range(C.WORDS) if got[i] != expected[i]]
        assert not wrong, 'word=%d got=%08x expected=%08x (%d words differ)\n%s' % (
            wrong[0], got[wrong[0]], expected[wrong[0]], len(wrong), result.stderr[-3000:])
        assert len(lines(result, 'Dispatch(3, 2, 2) translated')) == 1 and not lines(result, 'refused'), result.stderr[-3000:]
        layer = lines(result, 'x2w-d3d12 debug layer: ')
        errors = [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
        assert not errors, errors[0]
        print('debug layer: ' + ('enabled, no error message' if layer and '0x00000000' in layer[0] else 'unavailable'))

        got, result = dispatch(directory, consumer, env, 'dispatch-heap-outside')
        assert got == untouched, 'a refused Dispatch wrote the output'
        refused = lines(result, 'refused: ')
        census = lines(result, 'x2w-render compute census')
        assert len(refused) == 1 and OUTSIDE in refused[0], result.stderr[-3000:]
        assert len(census) == 3 and census[1].endswith(f'reason "{OUTSIDE}": 1 keys, 1 dispatches'), census
        print(f'startup_compute_dispatch_heap: PASS on {adapter} (all {C.WORDS} words match through heap record 2; '
              'untouched before translation and for a record outside the heap)')

        old_output = bytes.fromhex('060508f4100000fa')
        assert H.WORDS.count(old_output) == 1
        program = H.WORDS.replace(old_output, bytes.fromhex('060508f4200000fa'))
        (directory / 'program').write_bytes(program)
        native = dict(env, X2W_NATIVE_SHADERS=str(Path(dxc).parent), X2W_TEST_NATIVE_COMPUTE_WAIT='1')
        got, result = dispatch(directory, consumer, native, 'dispatch-heap-logical')
        for capability in ('the adapter has no 32-lane waves', 'the adapter reports shader model below 6.6'):
            if lines(result, capability):
                assert got == untouched
                print(f'Native heap selection skipped on {adapter}: {capability}')
                return
        assert got == expected and lines(result, 'outputs (frontend live)'), result.stderr
        got, result = dispatch(directory, consumer, native, 'dispatch-indirect-heap-logical')
        assert got == expected and not lines(result, 'ExecuteIndirect refused'), result.stderr
        read = bytes.fromhex(H.ENCODED[H.READ])
        # v_add_nc_u32 v7, 0x01000000, v4; buffer_load_dword v5, v7, s[16:19], 0 offen.
        wide_read = bytes.fromhex('ff080e4a00000001 001030e007050480')
        assert program.count(read) == 1
        (directory / 'program').write_bytes(program.replace(read, wide_read))
        got, result = dispatch(directory, consumer, native, 'dispatch-indirect-heap-logical-wide')
        assert got == expected and not lines(result, 'ExecuteIndirect refused'), result.stderr
        copied_mode = 'dispatch-indirect-heap-logical-wide-copied'
        native.pop('X2W_MESH86_MATERIAL_REFRESH', None)
        got, result = dispatch(directory, consumer, native, copied_mode)
        assert got == untouched and lines(result, 'a placed buffer that does not alias title memory'), result.stderr
        got, result = dispatch(directory, consumer, dict(native, X2W_MESH86_MATERIAL_REFRESH='1'), copied_mode)
        assert got == expected and lines(result, 'a submit-time refresh of title memory'), result.stderr
        assert not lines(result, 'ExecuteIndirect refused'), result.stderr
        (directory / 'program').write_bytes(program)
        # Read the GPU-written X group count using the same buffer as the indirect dispatch.
        # buffer_load_dword v5, off, s[16:19], 0 offset:4
        (directory / 'program').write_bytes(program.replace(read, bytes.fromhex('040030e000050480')))
        got, result = dispatch(directory, consumer, native, 'dispatch-indirect-heap-logical-shared')
        count = H.GROUPS[0] * H.GROUPS[1] * H.GROUPS[2] * H.GROUP[0] * H.GROUP[1] * H.GROUP[2]
        shared = [((C.KEY + i * C.STRIDE) & C.MASK) ^ (H.GROUPS[0] * 33)
                  if i < count else C.SENTINEL for i in range(C.WORDS)]
        assert got == shared and not lines(result, 'ExecuteIndirect refused'), result.stderr
        assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
        (directory / 'program').write_bytes(program)
        for mode, reason in (('outside', OUTSIDE), ('unbound', 'was not set since the compute root')):
            got, result = dispatch(directory, consumer, native, f'dispatch-heap-logical-{mode}')
            assert got == untouched and lines(result, reason), result.stderr
        # Rewrite the selected input into an equivalent byte-addressed view.
        # Use s26 as scratch so the output descriptor at s20-s23 stays intact.
        window = (sop2(SOP2['s_bfe_u32'], 26, 17, 255, 0xe0010) + sop2(SOP2['s_max_u32'], 26, 26, 129) +
                  sop2(SOP2['s_mul_i32'], 18, 18, 26) + bytes.fromhex(C.SPLICE[C.STRIDE_CLEAR]) +
                  bytes.fromhex(C.SPLICE[C.OOB_CLEAR]) + bytes.fromhex(C.SPLICE[C.OOB_RAW]))
        (directory / 'program').write_bytes(program.replace(read, window + read))
        got, result = dispatch(directory, consumer, native, 'dispatch-indirect-heap-logical')
        assert got == expected and lines(result, 'outputs (frontend live)') and not lines(result, 'ExecuteIndirect refused'), result.stderr
        print(f'Native root-selected buffer: direct and indirect readback match all {C.WORDS} words on {adapter}, '
              'including reads beyond 16 MiB and a late CPU write in a copied placement')

        # Only x=0 initializes s28. Save SCC at the join, then use it to
        # guard the ALU read. Reversing the second branch exposes the unbound path.
        write = bytes.fromhex(H.ENCODED[H.WRITE])
        assert program.count(write) == 1
        guarded = (0xBF06800E, 0xBF840001, 0xBE9C0381, 0xBE9E03FD, 0xBF06801E)
        variants = []
        for branch in (0xBF850001, 0xBF840001):
            scenario = program.replace(write, struct.pack('<7I', *guarded, branch, 0x4A0A0A1C) + write)
            (directory / 'program').write_bytes(scenario)
            got, result = dispatch(directory, consumer, env, 'dispatch-heap-logical')
            assert got == untouched
            published = lines(result, 'x2w-draw compute request')
            assert published and ' published ' in published[0], result.stderr
            variants.append((scenario, published[0].split()[3]))

        selected = dict(native, X2W_NATIVE_COMPUTE_RAW_HEAP_KEYS=','.join(key for _, key in variants))
        for scenario, _ in variants:
            (directory / 'program').write_bytes(scenario)
            got, result = dispatch(directory, consumer, selected, 'dispatch-heap-logical')
            if scenario == variants[0][0]:
                incremented = [value + 1 if i < count and i // 24 % H.GROUPS[0] == 0 else value
                               for i, value in enumerate(expected)]
                assert got == incremented and lines(result, 'outputs (frontend live)'), result.stderr
            else:
                assert got == untouched and lines(result, 'unbound numeric SGPR s28'), result.stderr


if __name__ == '__main__':
    if len(sys.argv) != 4 or sys.argv[3] not in ('warp', 'hardware'):
        sys.exit(__doc__)
    main(*sys.argv[1:])
