"""A second guest wave supplies an LDS gate for a first-wave raw atomic."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from native_compute_clear_check import write_request
from native_scalar_lds_check import ds, scalar, sop1, vmove


def program():
    # Root table s4 and group X s5. Save the execution mask for thread 0,
    # which clears the group flag and will own the eventual atomic.
    words = [sop1(3, 20, 4), sop1(3, 21, 128), 0xf408080a, 0xfa000020,
             0x7d040080, sop1(4, 14, 106), sop1(4, 126, 106),
             0xbf880003, vmove(2, 128), *ds(0x0d, 2, 2),
             sop1(4, 126, 193), 0xbf8a0000]

    # Thread 96 is in the high half of guest wave 1. Only group 0 lets
    # its comparison contribute. One lane of each guest wave ORs the
    # scalar predicate into the shared flag.
    words += [sop1(3, 10, 255), 96, 0x7d04000a, sop1(4, 8, 106),
              0xbf068005, scalar(0x0b, 10, 193, 128), scalar(0x0f, 8, 8, 10),
              sop1(4, 126, 129), vmove(3, 128), vmove(2, 253), *ds(0x0a, 3, 2),
              sop1(4, 126, 193), 0xbf8a0000,
              vmove(2, 128), *ds(0x36, 2, dst=2), 0xbf8cc07f,
              0x7e100502, 0xbf0d8008]

    # The uniform early exit must keep all group 1 guards intact. The
    # saved mask ensures only thread 0 in group 0 can increment its word.
    early_exit = len(words)
    words += [0xbf840000, sop1(4, 126, 14), 0xbf880004,
              scalar(0x1e, 9, 5, 130), vmove(0, 129), 0xe0c84000, 0x09080000]
    words[early_exit] |= len(words) - early_exit - 1
    return words + [0xbf810000]


def main(gpu, sdk, backend):
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        source, root = work / 'root.hlsl', work / 'root.bin'
        source.write_text('#define SIG "DescriptorTable(UAV(u0,numDescriptors=2))"', encoding='ascii')
        subprocess.run([Path(sdk) / 'dxc.exe', '-T', 'rootsig_1_1', '-E', 'SIG', '-Fo', root, source], check=True)
        # Packed slot-67 ABI, wave64, group dimensions (128,1,1), one
        # LDS allocation unit and group X enabled in RSRC2.
        sa = struct.pack('<7I', 0x4005cf00, 0x6c090102, 0, 128 | (1 << 16), 1, 0, 0x808a)
        marker = write_request(work, program(), root.read_bytes(), sa)
        result = work / 'values.bin'
        mode = '--direct-warp' if backend == 'warp' else '--direct'
        run = subprocess.run([gpu, sdk, marker, work / 'cache', '0', result, mode], capture_output=True, text=True)
        if run.returncode == 77:
            print(run.stderr)
            return 77
        assert run.returncode == 0, (run.stdout, run.stderr)
        observed = struct.unpack('<2064I', result.read_bytes())
        expected = [0x69696969] * len(observed)
        expected[8] += 1
        assert observed == tuple(expected), [(i, hex(a), hex(b)) for i, (a, b) in enumerate(zip(observed, expected))
                                             if a != b][:16]
    print('One upper-half vote enabled exactly one atomic across guest waves; the zero-vote group and guards are intact.')
    return 0


if __name__ == '__main__':
    sys.exit(main(*sys.argv[1:]))
