"""Check a terminal packed color export using source-built slot-57 shaders."""
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

from native_direct_container_check import publish, words


def main():
    compiler, sdk = sys.argv[1:]
    end = 0xbf810000
    vertex = words(0x7e020b00, 0xf80008cf, 0x01010101, end)
    root = b"DXBC" + bytes(16) + words(1, 68, 1, 36) + b"RTS0" + words(24, 2, 0, 24, 0, 24, 0)
    # v_fma_mixlo_f16 v5, 1.0, 1.0, 0.0
    low_fma = (0xcc210005, 242 | (242 << 9) | (128 << 18))
    packed_rg = (0xf8001c03, 5)
    with TemporaryDirectory() as tmp:
        folder = Path(tmp)
        for name, pixel, accepted in (
            ("terminal-rg", words(*low_fma, *packed_rg, end), True),
            # A defined old G (2.0 as binary16) survives the R-only write.
            ("defined-g", words(0x7e0a02ff, 0x40000000, *low_fma, *packed_rg, end), True),
            # Neither an ordinary 32-bit export nor a preceding full-word
            # consumer has the terminal packed export's partial-write contract.
            ("full-word", words(*low_fma, 0xf8001801, 5, end), False),
            ("earlier-read", words(*low_fma, 0x7e000305, *packed_rg, end), False),
        ):
            request = folder / name
            key = publish(request, pixel, vertex, root, slot57_inputs=(2, 1))
            output = folder / "output"
            result = subprocess.run([compiler, sdk, folder / "cache", "gfx1013-container-pair",
                                     "--requests", request, output], capture_output=True, text=True)
            if not accepted:
                assert result.returncode and "unsupported pixel entry VGPR 5" in result.stderr, result
                continue
            assert result.returncode == 0, result.stderr
            dump = subprocess.check_output([Path(sdk) / "dxc.exe", "-dumpbin", output / f"{key}.ps.cso"], text=True)
            stores = [line for line in dump.splitlines() if "call void @dx.op.storeOutput.f32" in line]
            assert len(stores) == 2, dump
            assert "i8 0," in stores[0] and "i8 1," in stores[1], dump
            # The low output is produced by the FMA and the high output
            # retains precisely the high half selected by this AND.
            assert "call float @dx.op.tertiary.f32(i32 46," in dump, dump
            incoming = 0x40000000 if name == "defined-g" else 0
            assert f"and i32 {incoming}, -65536" in dump, dump
    print("terminal packed R/G export and full-word rejection verified")


if __name__ == "__main__":
    main()
