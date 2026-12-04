"""Check that only a proven zero D16 image store can broadcast to a wider UAV."""

from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from native_compute_clear_check import write_request
from native_image_atomic_check import image_atomic
from native_read_write_texture_check import compile_pending, root_signature
from startup_compute_dispatch_texture_check import clean, lines, run
from startup_compute_image_store_check import ARRAY_PROLOGUE, RSRC2
from startup_compute_request_check import DATA, prepare
from startup_compute_translate_check import state_a


def program(case):
    words = [int.from_bytes(ARRAY_PROLOGUE[i:i + 4], "little") for i in range(0, len(ARRAY_PROLOGUE), 4)]
    words += [0xBF8CC07F]                 # s_waitcnt lgkmcnt(0)
    if case == "exec-widened":
        words += [0xBEFE03FF, 0x55]       # s_mov_b32 exec_lo, 0x55
    if case == "original-nonzero":
        words += [0x7E0C02FF, 0x3C00]    # v_mov_b32 v6, half encoding of 1.0
    else:
        words += [0xD7000006, 0x00010080] # v_lshrrev_b64 v[6:7], 0, 0
    words += [0x7E0E0310]                 # v_mov_b32 v7, v16 (other half of the pair)
    if case == "overwritten":
        words += [0x7E0C0300]            # v_mov_b32 v6, v0 (store source)
    if case == "exec-widened":
        words += [0xBEFE04C1]            # s_mov_b64 exec, -1
    words += [0xF0201108, 0x80060608]
    if case == "mixed-slot":
        words += [0x7E0C0300]            # v_mov_b32 v6, v0 (full-store payload)
        words += [0xF0201F08, 0x00060608] # image_store v[6:9], v[8:9], s[24:31] dmask:0xf
    if case == "mixed-unproven":
        words += [0x7E0C0300]            # v_mov_b32 v6, v0 (unknown half)
        words += [0xF0201108, 0x80060608] # another scalar D16 store into the same slot
    if case == "mixed-atomic":
        words[-2:] = [0xF0201F08, 0x00060608] # full store and atomic use the same slot
        words += image_atomic("add", data=6, resource=24)
    return words + [0xBF810000]


def main(cli, sdk):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        root = root_signature(sdk, work).read_bytes()
        cache = work / "cache"
        state = state_a((4, 2, 1), RSRC2)
        for case in ("zero", "overwritten", "exec-widened", "original-nonzero", "mixed-slot", "mixed-unproven",
                     "mixed-atomic"):
            for uint in (False, True):
                trace = work / f"{case}-{uint}"
                trace.mkdir()
                marker = write_request(trace, program(case), root, state)
                if uint:
                    marker.with_suffix(".uav_views").write_text("uint-uav1\n1 64 1\n")
                result = subprocess.run([cli, sdk, cache, "--dump-ir", "gfx1013-direct-cs@0",
                                         "--requests", trace, trace], capture_output=True, text=True, timeout=40)
                key = marker.stem.removeprefix("req_")
                manifest_path = trace / f"{key}.txt"
                if uint and case not in ("zero", "mixed-slot", "mixed-atomic"):
                    assert result.returncode and not manifest_path.exists(), (case, result.stdout, result.stderr)
                    assert "unsupported R32_UINT image store operands" in result.stdout + result.stderr
                    continue
                assert result.returncode == 0, (case, result.stdout, result.stderr)
                manifest = manifest_path.read_text()
                ir = (trace / f"{key}.cs.cso.ir").read_text()
                stores = [line for line in ir.splitlines() if "call void @dx.op.textureStore" in line]
                store = stores[0]
                if uint:
                    qualifier = "" if case == "mixed-atomic" else " bits_store"
                    assert f"uav 0 tex2d uint table 1 64 channels 1{qualifier}\n" in manifest, manifest
                    assert "@dx.op.textureStore.i32" in store
                    if case != "mixed-atomic":
                        assert store.endswith("i32 0, i32 0, i32 0, i32 0, i8 15)")
                    assert sum(line.startswith("uav ") for line in manifest.splitlines()) == 1, manifest
                    if case == "mixed-slot":
                        assert len(stores) == 2 and all("%dx.types.Handle %h1_0" in text for text in stores), stores
                        payload = re.search(r"i32 (%\w+), i32 \1, i32 \1, i32 \1, i8 15\)$", stores[1])
                        assert "@dx.op.textureStore.i32" in stores[1] and payload, stores[1]
                    if case == "mixed-atomic":
                        atomic = next(line for line in ir.splitlines() if "call i32 @dx.op.atomicBinOp" in line)
                        assert "%dx.types.Handle %h1_0" in atomic
                        assert "bits_store" not in manifest
                elif case == "zero":
                    assert "uav 0 tex2d float table 1 64 channels 4 zero_broadcast\n" in manifest, manifest
                    assert re.search(r"(float 0\.0, ){4}i8 15\)$", store), store
                elif case == "mixed-atomic":
                    assert "uav 0 tex2d float table 1 64 channels 4\n" in manifest, manifest
                    assert "uav 1 tex2d uint table 1 64 channels 1\n" in manifest, manifest
                    assert "bits_store" not in manifest
                else:
                    assert "uav 0 tex2d float table 1 64 channels 1\n" in manifest, manifest
                    assert "zero_broadcast" not in manifest and "legacyF16ToF32" in ir, manifest
                    if case == "mixed-slot":
                        assert "uav 1 tex2d float table 1 64 channels 4\n" in manifest, manifest
        print("Proven D16 zero broadcasts; unknown stores stay scalar and mixed atomic slots keep R32_UINT")


def gpu(cli, sdk, consumer):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        cache, env = prepare(work)
        env.update(X2W_D3D12_LIST_NOOP="1", X2W_D3D12_DEBUG="1", X2W_TEST_DISPATCH_HARDWARE="1",
                   X2W_TEST_COMPUTE_ROOT=str(root_signature(sdk, work)))
        env.pop("X2W_NATIVE_SHADERS", None)
        (work / "data").write_bytes(DATA)
        (work / "state").write_bytes(state_a((4, 2, 1), RSRC2))
        untouched = list(range(0x5000, 0x5400))
        cleared = untouched.copy()
        for y in range(2):
            for x in range(8):
                first = 4 * (y * 32 + x)
                cleared[first:first + 4] = [0, 0, 0, 0]
        for case in ("zero", "original-nonzero"):
            words = program(case)
            (work / "program").write_bytes(struct.pack(f"<{len(words)}I", *words))
            got, result = run(work, consumer, env, "texture-store", "<1024H")
            assert got == untouched and lines(result, "Dispatch(2, 1, 1) refused: no translation"), result.stderr[-3000:]
            compile_pending(cli, sdk, work / "compiler-cache", cache, cache)
            got, result = run(work, consumer, env, "texture-store", "<1024H")
            if case == "zero":
                assert got == cleared and lines(result, "Dispatch(2, 1, 1) translated"), result.stderr[-3000:]
                layer = clean(result)
            else:
                refusal = "Dispatch(2, 1, 1) refused: an exact-width image store requires a matching output texture channel count"
                assert got == untouched and len(lines(result, refusal)) == 1, result.stderr[-3000:]
        print(f"D16 zero cleared all RGBA halves of 16 texels, nonzero stayed untouched; debug layer {layer}")

        env.update(X2W_NATIVE_SHADERS=sdk, X2W_TEST_NATIVE_COMPUTE_WAIT="1")
        data = list(b"\xa5" * 256)
        expected = data.copy()
        expected[:8] = expected[32:40] = [0] * 8
        for case in ("zero", "original-nonzero"):
            words = program(case)
            (work / "program").write_bytes(struct.pack(f"<{len(words)}I", *words))
            got, result = run(work, consumer, env, "texture-store-r8-bits", "<256B")
            if case == "zero":
                assert got == expected and lines(result, "Dispatch(2, 1, 1) translated"), result.stderr[-3000:]
                clean(result)
            else:
                assert got == data and lines(result, "Dispatch(2, 1, 1) refused:"), result.stderr[-3000:]
        print("R8_UINT cleared the same 16 texels through the bitwise store variant")


if __name__ == "__main__":
    if len(sys.argv) == 3:
        main(*sys.argv[1:])
    else:
        gpu(*sys.argv[1:])
