"""A translated compute program whose input is the resource heap record a word of a table buffer indexes (slot 14).

usage: startup_compute_dispatch_heap_word_check.py <startup_stream_consumer> <dxc> <warp|hardware>

The consumer creates the program of startup_gfx2hlsl_heap_word_check.py as a device slot 67 pipeline and records it
as startup_compute_dispatch_heap_check.py does, with root constant word 2 set to 1 and a buffer in the recording's
upload memory (list slot 148) at table byte 96. Word 288 + 336 * 1 of that buffer is 2, the heap record of the
input. Heap records 0 and 1 hold the output's descriptor and every other word of the buffer names one of them, so
a dispatch that ignores the word, the root constant, its scale or the byte offset is refused instead of passing.
Runs sharing one cache:

1. before translation: the request is published and the Dispatch is refused with "no translation";
2. after gfx2hlsl.py --pending with DXC: the manifest names the word and all 320 words equal the expectation of
   case A of startup_gfx2hlsl_compute_check.py;
3. dispatch-heap-word-outside (the word is 0x07ffffff, a record past the heap), dispatch-heap-word-past (the
   buffer ends at the word) and dispatch-heap-word-placed (the buffer is the placed input, not upload memory):
   each refused with one logged reason, every output word keeps the sentinel and the input is unchanged.
Exit 77 when the adapter is not available.
"""
import os
from math import prod
from pathlib import Path
import re
from statistics import median
import struct
import subprocess
import sys
import tempfile

import startup_gfx2hlsl_compute_check as C
import startup_gfx2hlsl_heap_record_check as H
import startup_gfx2hlsl_heap_word_check as W
from startup_compute_dispatch_check import dispatch, lines
from startup_compute_request_check import DATA, prepare
from startup_compute_translate_check import state_a
from startup_stream_check import gfx2hlsl as G

CONTROLS = (
    ('dispatch-heap-word-outside', "a heap record is outside the list's view heap"),
    ('dispatch-heap-word-past', 'a heap index word is outside its table buffer'),
    ('dispatch-heap-word-placed', "a heap index word is not in the list's upload memory"),
)

def check_heap_sync(directory, consumer, native, expected, null_expected):
    pattern = re.compile(r'raw heap sync: (\S+) scanned=(\d+) compared=(\d+) record-ns=(\d+)')
    samples = 25
    slots = 1000000 if os.environ.get('X2W_TEST_RAW_HEAP_BENCH') else 520
    change_count = {5: 256, 10: 256, 15: 256, 20: slots % 256 or 256}
    readback = directory / 'raw-heap-sync.bin'
    for backing in ('write-watch', 'compare'):
        mode = 'dispatch-indirect-heap-mapped-sync' + ('-external' if backing == 'compare' else '')
        for diagnostic in ('full', '1'):
            readback.unlink(missing_ok=True)
            got, result = dispatch(directory, consumer, dict(native, X2W_DIAG_RAW_HEAP_SYNC=diagnostic,
                                   X2W_TEST_RAW_HEAP_READBACK=str(readback)), mode)
            assert got == expected and not lines(result, 'ExecuteIndirect refused'), result.stderr[-4500:]
            errors = [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
            assert not errors, (backing, diagnostic, errors[:5])
            outputs = list(struct.iter_unpack(f'<{C.WORDS}I', readback.read_bytes()))
            assert len(outputs) == samples, len(outputs)
            for sample, output in enumerate(outputs):
                assert list(output) == (null_expected if 5 <= sample < 10 else expected), (backing, diagnostic, sample)

            rows = pattern.findall(result.stderr)
            assert len(rows) == samples and {row[0] for row in rows} == {
                'full' if diagnostic == 'full' else backing}, rows
            scanned, compared, elapsed = (list(map(int, values)) for values in zip(*(row[1:] for row in rows)))
            wanted = [slots] * samples if diagnostic == 'full' else [slots] + [
                change_count.get(i, 0) for i in range(1, samples)]
            # Include the first two recordings in the warmup. Write-watch may
            # report pages again on the second call even when pixels agree.
            if backing == 'write-watch' and diagnostic == '1':
                assert 0 <= scanned[1] <= slots, scanned
                wanted[1] = scanned[1]
            assert scanned == wanted, (backing, diagnostic, scanned)
            if diagnostic == '1' and backing == 'compare':
                assert compared[0] == 0 and len(set(compared[1:])) == 1 and compared[1] >= slots * 32, compared
            else:
                assert not any(compared), compared
            reused = [int(row) for row in re.findall(r'raw heap descriptors: reused=([01])', result.stderr)]
            assert len(reused) == samples, result.stderr[-4500:]
            if diagnostic == 'full':
                assert not any(reused), reused
            else:
                assert reused[0] == reused[5] == reused[10] == 0, reused
                assert all(reused[sample] for sample in (2, 3, 4, 6, 7, 8, 9, 11, 12, 13, 14)), reused
            warm_us = median(elapsed[2:]) / 1000
            print(f'Raw heap sync {backing} {rows[0][0]}: warmup {scanned[:2]} slots, '
                  f'warm {sum(scanned[2:])} slots and {sum(compared[2:])} compared bytes in {samples - 2} recordings, '
                  f'median {warm_us:.1f} us')


def check_native_map(directory, consumer, dxc, env, untouched, expected):
    # Use a different stage key so the legacy manifest cannot mask a native compiler refusal.
    old_output = bytes.fromhex('060508f4100000fa')
    assert W.WORDS.count(old_output) == 1
    program = W.WORDS.replace(old_output, bytes.fromhex('060508f4200000fa'))
    (directory / 'program').write_bytes(program)
    mode = 'dispatch-indirect-heap-mapped'
    got, result = dispatch(directory, consumer, env, mode)
    assert got == untouched and lines(result, 'ExecuteIndirect refused'), result.stderr[-3000:]
    published = lines(result, 'x2w-draw compute request')
    assert published and ' published ' in published[0], result.stderr[-3000:]
    native = dict(env, X2W_NATIVE_SHADERS=str(Path(dxc).parent), X2W_TEST_NATIVE_COMPUTE_DELAY_MS='100',
                  X2W_NATIVE_COMPUTE_RAW_HEAP_KEY=published[0].split()[3])
    defer_address_srv = (native.get('X2W_D3D12_INLINE_DESCRIPTORS') == '1' and
                         native.get('X2W_D3D12_DEFER_ADDRESS_SRV') == '1')
    if defer_address_srv:
        native['X2W_D3D12_BUDGET'] = '1'
    native.pop('X2W_TEST_NATIVE_COMPUTE_WAIT', None)
    got, result = dispatch(directory, consumer, native, mode)
    for capability in ('the adapter has no 32-lane waves', 'the adapter reports shader model below 6.6',
                       'the adapter cannot directly index the resource heap'):
        if lines(result, capability):
            assert got == untouched
            print(f'Native GPU-selected raw heap skipped: {capability}')
            return
    assert got == expected and lines(result, 'outputs (frontend live)'), result.stderr[-5000:]
    assert lines(result, '520 logical slots, 1 mapped, 1 unavailable'), result.stderr[-3000:]
    assert not lines(result, 'ExecuteIndirect refused'), result.stderr[-3000:]
    key = native['X2W_NATIVE_COMPUTE_RAW_HEAP_KEY']
    snapshot_dir = directory / 'compute-snapshot'
    snapshot_dir.mkdir()
    snapshot = dict(native, X2W_DRAW_DUMP_DIR=str(snapshot_dir), X2W_COMPUTE_SNAPSHOT_KEY=key)
    got, result = dispatch(directory, consumer, snapshot, mode)
    assert got == expected and not lines(result, 'ExecuteIndirect refused'), result.stderr[-3000:]
    assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]

    def words(part):
        data = (snapshot_dir / f'compute-{key}-1-{part}-0.bin').read_bytes()
        return list(struct.unpack(f'<{len(data) // 4}I', data))

    assert words('arguments') == list(H.GROUPS)
    assert words('before') == untouched
    assert words('after') == expected
    heap_map = words('heap-map')
    assert len(words('input')) and len(heap_map)
    logical = 258  # the mapped fixture puts its input on the second descriptor page
    packed_entry = heap_map[heap_map[logical >> 8] + (logical & 255)]
    view_rows = (snapshot_dir / f'compute-{key}-1-views-0.bin').read_bytes()
    assert any(slot == logical and result == 0 and packed == packed_entry and address and size
               for slot, result, packed, address, _offset, size in struct.iter_unpack('<6Q', view_rows))
    assert not list(snapshot_dir.glob(f'compute-{key}-2-*.bin'))
    written = prod(H.GROUPS) * prod(H.GROUP)
    null_expected = [((C.KEY + i * C.STRIDE) & C.MASK) if i < written else C.SENTINEL for i in range(C.WORDS)]
    check_heap_sync(directory, consumer, native, expected, null_expected)
    for control in ('outside', 'alias', 'empty', 'swizzled'):
        got, result = dispatch(directory, consumer, native, f'{mode}-{control}')
        assert got == null_expected and not lines(result, 'ExecuteIndirect refused'), (control, result.stderr[-3000:])
        assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
    gpu_copy = dict(native, X2W_TRANSLATED_INDIRECT_COPY_RANGES='1', X2W_D3D12_TITLE_COPY_SNAPSHOT='0',
                    X2W_TRANSLATED_INDIRECT_CROSS_LIST_COPY='0', X2W_D3D12_LINEAR_BUFFERS='0',
                    X2W_TRANSLATED_TITLE_INPUT_SNAPSHOT='0')
    for view, flags in (('raw-view', native), ('exact', gpu_copy)):
        got, result = dispatch(directory, consumer, flags, f'{mode}-{view}')
        assert got == expected and lines(result, '520 logical slots, 1 mapped, 1 unavailable'), (view, result.stderr[-5000:])
        assert not lines(result, 'ExecuteIndirect refused'), result.stderr[-3000:]
        assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
    got, result = dispatch(directory, consumer, dict(gpu_copy, X2W_DIAG_RAW_HEAP_SYNC='1'), f'{mode}-over-copy-budget')
    assert got == expected and lines(result, '520 logical slots, 6 mapped, 1 unavailable'), result.stderr[-5000:]
    assert lines(result, '6 rebased, 5 physical descriptors'), result.stderr[-5000:]
    assert any(re.search(r'\bplaced-hits=[1-9]\d*\b', line) for line in lines(result, 'raw heap sync')), result.stderr[-5000:]
    assert not lines(result, 'ExecuteIndirect refused'), result.stderr[-5000:]
    assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
    got, result = dispatch(directory, consumer, dict(native, X2W_MESH86_MATERIAL_REFRESH='1'), f'{mode}-copied-index')
    assert got == expected and lines(result, 'a submit-time refresh of title memory'), result.stderr
    assert not lines(result, 'ExecuteIndirect refused'), result.stderr
    got, result = dispatch(directory, consumer, dict(native, X2W_MESH86_MATERIAL_REFRESH='1'), f'{mode}-adopted-view')
    assert got == expected and lines(result, 'a submit-time refresh of title memory'), result.stderr
    assert lines(result, 'bytes, 1 refreshed') and not lines(result, 'ExecuteIndirect refused'), result.stderr
    assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
    got, result = dispatch(directory, consumer, dict(snapshot, X2W_MESH86_MATERIAL_REFRESH='0'), f'{mode}-copied-view')
    assert got == null_expected and not lines(result, 'ExecuteIndirect refused'), result.stderr
    unresolved = (snapshot_dir / f'compute-{key}-1-unresolved-0.bin').read_bytes()
    reason, low, high, size, flags = next(row[1:] for row in struct.iter_unpack('<6I', unresolved) if row[0] == logical)
    assert low | (high & 0xffff) and size and flags
    assert f'capture=1 reason={reason} an input is in a placed buffer that does not alias title memory' in result.stderr
    got, result = dispatch(directory, consumer, dict(native, X2W_MESH86_MATERIAL_REFRESH='1'), f'{mode}-copied-view')
    assert got == expected and 'dynamic copied view: refreshed 4096 of 24576 bytes' in result.stdout, result.stderr
    assert lines(result, 'bytes, 1 refreshed') and not lines(result, 'ExecuteIndirect refused'), result.stderr
    assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
    readback = directory / 'address-view-first-submit.bin'
    address_snapshots = directory / 'address-view-snapshot'
    address_snapshots.mkdir()
    replayed = expected.copy()
    replayed[0] = (((C.input_word(0) ^ 0x6b4cf2e1) * 33) & C.MASK) ^ C.KEY
    for refresh, first, second in (('0', null_expected, null_expected), ('1', expected, replayed)):
        readback.unlink(missing_ok=True)
        got, result = dispatch(directory, consumer, dict(native, X2W_MESH86_MATERIAL_REFRESH=refresh,
                               X2W_DIAG_RAW_HEAP_SYNC='1',
                               X2W_TEST_RAW_HEAP_READBACK=str(readback), X2W_COMPUTE_SNAPSHOT_KEY=key,
                               X2W_DRAW_DUMP_DIR=str(address_snapshots)), f'{mode}-address-view')
        assert list(struct.unpack(f'<{C.WORDS}I', readback.read_bytes())) == first, result.stderr[-5000:]
        assert got == second and not lines(result, 'ExecuteIndirect refused'), result.stderr[-5000:]
        assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
        if refresh == '1':
            checks = re.findall(r'resolve-ns=(\d+).* address-ranges=(\d+) address-range-hits=(\d+)', result.stderr)
            assert len(checks) == 1 and checks[0][1:] == ('3', '254'), result.stderr[-5000:]
            if defer_address_srv:
                assert lines(result, 'slot70 address SRV deferred objects='), result.stderr
                assert not lines(result, 'slot70 address SRV upload mode='), result.stderr
            print(f'Address-only raw heap: 3 range checks, 254 exact-window hits, {int(checks[0][0]) / 1000:.1f} us to resolve')
    unresolved = (address_snapshots / f'compute-{key}-1-unresolved-0.bin').read_bytes()
    reason = next(reason for slot, reason, *_ in struct.iter_unpack('<6I', unresolved) if slot == 260)
    assert f"capture=1 reason={reason} an address-only compute SRV's refresh pages are no longer readable" in result.stderr
    address_rows = (address_snapshots / f'compute-{key}-1-views-0.bin').read_bytes()
    packed_views = {slot: packed for slot, status, packed, _, _, _
                    in struct.iter_unpack('<6Q', address_rows) if status == 0}
    assert packed_views[258] == packed_views[515] != packed_views[261], packed_views
    address_views = {slot: (address, offset, size) for slot, status, _, address, offset, size
                     in struct.iter_unpack('<6Q', address_rows) if status == 0}
    address, offset, size = address_views[258]
    assert address and address_views[261] == (address, offset + 4, size - 8), address_views
    assert address_views[515] == address_views[258], address_views

    leased_readback = directory / 'leased-address-view-batch.bin'
    leased = dict(native, X2W_XMEM_PERMISSIVE='1', X2W_XMEM_GPU_MIRROR='1', X2W_XMEM_LAZY_COMMIT='0',
                  X2W_XMEM_SHARED_VIEWS='1', X2W_TEST_RAW_HEAP_READBACK=str(leased_readback),
                  X2W_DIAG_RAW_HEAP_SYNC='1', X2W_D3D12_VIEW_CONTENT_TOKENS='1')
    for refresh, old_page, new_page in (('0', null_expected, null_expected), ('1', expected, replayed)):
        leased_readback.unlink(missing_ok=True)
        got, result = dispatch(directory, consumer, dict(leased, X2W_MESH86_MATERIAL_REFRESH=refresh),
                               f'{mode}-leased-address-view')
        outputs = [list(words) for words in struct.iter_unpack(f'<{C.WORDS}I', leased_readback.read_bytes())]
        assert outputs == [old_page, new_page, old_page], (refresh, [row[:4] for row in outputs], result.stderr[-5000:])
        assert got == new_page and not lines(result, 'ExecuteIndirect refused'), result.stderr[-5000:]
        assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
        expected_checks = (1, 256, 0) if refresh == '1' else (0, 0, 0)
        checks = re.findall(r'address-pages=(\d+) address-page-hits=(\d+) address-ranges=(\d+)', result.stderr)
        assert [tuple(map(int, row)) for row in checks] == [expected_checks] * 2, result.stderr[-5000:]
        if refresh == '1':
            seeds = [int(row) for row in re.findall(r'\baddress-seeds=(\d+)\b', result.stderr)]
            assert seeds[0] == 0 and seeds[1] > 0, (seeds, result.stderr[-5000:])
        if defer_address_srv and refresh == '1':
            assert lines(result, 'slot70 address SRV deferred objects='), result.stderr
            assert not lines(result, 'slot70 address SRV upload mode='), result.stderr
            print('Address-only leased raw heap: both mapping generations matched without an eager slot70 upload')

    store = bytes.fromhex(H.ENCODED[H.WRITE])
    assert program.count(store) == 1
    # buffer_store_format_xyzw v[5:8], v3, s[20:23], 0 idxen
    (directory / 'program').write_bytes(program.replace(store, bytes.fromhex('00201ce003050580')))
    got, result = dispatch(directory, consumer, env, f'{mode}-typed')
    assert got == untouched and lines(result, 'ExecuteIndirect refused'), result.stderr
    published = lines(result, 'x2w-draw compute request')
    assert published and ' published ' in published[0], result.stderr
    native['X2W_NATIVE_COMPUTE_RAW_HEAP_KEY'] = published[0].split()[3]
    got, result = dispatch(directory, consumer, native, f'{mode}-typed')
    assert got == expected and not lines(result, 'ExecuteIndirect refused'), result.stderr
    assert not [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
    got, result = dispatch(directory, consumer, native, f'{mode}-typed-wide')
    assert got == untouched and lines(result, 'not a typed buffer UAV of the stored width'), result.stderr
    print(f'Native GPU-selected raw heap: all {C.WORDS} words match for token, hardware and exact-offset views')
    print('Formatted XYZW stores match through a scalar R32_UINT UAV and reject a four-channel UAV in this variant')


def main(consumer, dxc, adapter):
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        cache, env = prepare(directory)
        env.update(X2W_D3D12_LIST_NOOP='1', X2W_D3D12_DEBUG='1')  # guest lists; debug-layer messages go to the log
        if adapter == 'hardware':
            env['X2W_TEST_DISPATCH_HARDWARE'] = '1'
        (directory / 'compute_root').write_bytes(H.root_blob(table_range=True))
        env['X2W_TEST_COMPUTE_ROOT'] = str(directory / 'compute_root')
        assert H.GROUPS == (3, 2, 2) and W.FORM == '288 rootconst 0 2 times 336', 'the consumer hard-codes these'
        (directory / 'program').write_bytes(W.WORDS)
        (directory / 'data').write_bytes(DATA)
        (directory / 'state').write_bytes(state_a(H.GROUP, H.RSRC2))
        untouched, expected = [C.SENTINEL] * C.WORDS, C.expected('A')
        assert expected != untouched

        got, result = dispatch(directory, consumer, env, 'dispatch-heap-word')
        print(result.stdout, end='')
        assert got == untouched, 'a Dispatch without a translation wrote the output'
        assert len(lines(result, 'Dispatch(3, 2, 2) refused: no translation')) == 1, result.stderr[-3000:]
        published = lines(result, 'x2w-draw compute request')
        assert published and ' published ' in published[0], result.stderr[-3000:]
        key = int(published[0].split()[3], 16)

        out = subprocess.run([sys.executable, '-B', G.__file__, '--pending', cache], check=True, capture_output=True,
                             text=True, env=dict(os.environ, X2W_DXC=dxc)).stdout
        assert f'{key:016x}: ok' in out, out
        assert (cache / f'{key:016x}.txt').read_text() == W.MANIFEST % W.FORM

        got, result = dispatch(directory, consumer, env, 'dispatch-heap-word')
        wrong = [i for i in range(C.WORDS) if got[i] != expected[i]]
        assert not wrong, 'word=%d got=%08x expected=%08x (%d words differ)\n%s' % (
            wrong[0], got[wrong[0]], expected[wrong[0]], len(wrong), result.stderr[-3000:])
        assert len(lines(result, 'Dispatch(3, 2, 2) translated')) == 1 and not lines(result, 'refused'), result.stderr[-3000:]
        layer = lines(result, 'x2w-d3d12 debug layer: ')
        errors = [line for line in lines(result, 'x2w-d3d12-debug ') if ' sev=0 ' in line or ' sev=1 ' in line]
        assert not errors, errors[0]
        print('debug layer: ' + ('enabled, no error message' if layer and '0x00000000' in layer[0] else 'unavailable'))

        for mode, reason in CONTROLS:
            got, result = dispatch(directory, consumer, env, mode)
            assert got == untouched, '%s: a refused Dispatch wrote the output' % mode
            refused = lines(result, 'refused: ')
            census = lines(result, 'x2w-render compute census')
            assert len(refused) == 1 and reason in refused[0], '%s:\n%s' % (mode, result.stderr[-3000:])
            assert len(census) == 3 and census[1].endswith(f'reason "{reason}": 1 keys, 1 dispatches'), (mode, census)
        print(f'startup_compute_dispatch_heap_word: PASS on {adapter} (all {C.WORDS} words match through the index word; '
              f'untouched before translation and for {len(CONTROLS)} refused controls)')
        check_native_map(directory, consumer, dxc, env, untouched, expected)


if __name__ == '__main__':
    if len(sys.argv) != 4 or sys.argv[3] not in ('warp', 'hardware'):
        sys.exit(__doc__)
    main(*sys.argv[1:])
