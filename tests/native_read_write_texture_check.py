"""Check a fixed gfx1013 image read/modify/write without a GPU."""

from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from native_compute_clear_check import write_request
from startup_compute_dispatch_check import lines
from startup_compute_dispatch_texture_check import clean, run
from startup_compute_image_store_check import ARRAY_PROLOGUE, RSRC2
from startup_compute_request_check import DATA, prepare
from startup_compute_translate_check import state_a


def program(case):
    # Both operations use table 1 + 64. The result modifies the loaded red
    # component before it writes all four channels to the same texel.
    words = list(int.from_bytes(ARRAY_PROLOGUE[i:i + 4], "little")
                 for i in range(0, len(ARRAY_PROLOGUE), 4))
    words += [
        0xBF8CC07F,                  # s_waitcnt lgkmcnt(0)
        0xF0001F08, 0x00060E08,      # image_load v[14:17], v[8:9], s[24:31] unorm
        0xBF8C3F70,                  # s_waitcnt vmcnt(0)
        0x7E1C0310,                  # v_mov_b32 v14, v16
    ]
    if case == "changed-coordinate":
        words += [0x7E100280]        # v_mov_b32 v8, 0
    words += [0xF0201F08, 0x00060E08, 0xBF810000]
    return words


def root_signature(sdk, work, uav=True):
    layout = work / "root.hlsl"
    root_path = work / "compute_root"
    register = "UAV(u0" if uav else "SRV(t0"
    layout.write_text('#define ROOT "RootConstants(num32BitConstants=3, b0), '
                      f'DescriptorTable({register}, numDescriptors=1, offset=2))"\n')
    subprocess.run([Path(sdk) / "dxc.exe", "-T", "rootsig_1_1", "-E", "ROOT",
                    "-Fo", root_path, layout], check=True)
    return root_path


def compile_pending(cli, sdk, cache, requests, output):
    result = subprocess.run([cli, sdk, cache, "--dump-ir", "gfx1013-direct-cs@0",
                             "--requests", requests, output], capture_output=True, text=True, timeout=45)
    assert result.returncode == 0, (result.stdout, result.stderr)


def controls(cli, sdk):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        cache = work / "cache"
        for case in ("same-uav", "changed-coordinate", "srv-declaration"):
            trace = work / case
            trace.mkdir()
            root_path = root_signature(sdk, trace, uav=case != "srv-declaration")
            marker = write_request(trace, program(case), root_path.read_bytes(), state_a((4, 2, 1), RSRC2))
            compile_pending(cli, sdk, cache, trace, trace)
            key = marker.stem.removeprefix("req_")
            manifest = (trace / f"{key}.txt").read_text()
            ir = (trace / f"{key}.cs.cso.ir").read_text()
            load = re.search(r"@dx.op.textureLoad\.f32\(i32 66, %dx.types.Handle (%\w+), i32 (\w+)", ir)
            store = re.search(r"@dx.op.textureStore\.f32\(i32 67, %dx.types.Handle (%\w+)", ir)
            assert load and store, (case, manifest)
            if case == "same-uav":
                assert load.group(1) == store.group(1) and load.group(2) == "undef", (case, manifest)
                assert "uav 0 tex2d float table 1 64 channels 4 typed_load\n" in manifest, manifest
                assert not any(line.startswith("srv ") for line in manifest.splitlines()), manifest
                assert "br i1 " in ir and "readImage" in ir and "finishImage" in ir
            else:
                assert load.group(1) != store.group(1) and load.group(2) == "0", (case, manifest)
                assert "typed_load" not in manifest and "srv 0 tex2d table 1 64" in manifest, manifest
    print("Fixed same-slot RGBA read and write use one UAV; coordinate and root-range controls keep separate views")


def gpu(cli, sdk, consumer, adapter):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        cache, env = prepare(work)
        env.update(X2W_D3D12_LIST_NOOP="1", X2W_D3D12_DEBUG="1",
                   X2W_TEST_COMPUTE_ROOT=str(root_signature(sdk, work)))
        env.pop("X2W_NATIVE_SHADERS", None)
        env.pop("X2W_TEST_DISPATCH_HARDWARE", None)
        if adapter == "hardware":
            env["X2W_TEST_DISPATCH_HARDWARE"] = "1"
        shader = program("same-uav")
        (work / "program").write_bytes(struct.pack(f"<{len(shader)}I", *shader))
        (work / "data").write_bytes(DATA)
        (work / "state").write_bytes(state_a((4, 2, 1), RSRC2))

        layout = "<1024H"
        untouched = list(range(0x5000, 0x5400))
        expected = untouched.copy()
        # The two 4x2 groups together cover x=0..7, y=0..1.
        for y in range(2):
            for x in range(8):
                red = 4 * (y * 32 + x)
                expected[red] = untouched[red + 2]
        positive = "texture-store-compact-uav"
        got, result = run(work, consumer, env, positive, layout)
        assert got == untouched and lines(result, "Dispatch(2, 1, 1) refused: no translation"), result.stderr[-3000:]
        key = lines(result, "x2w-draw compute request")[0].split()[3]
        compile_pending(cli, sdk, work / "compiler-cache", cache, cache)
        manifest = (cache / f"{key}.txt").read_text()
        assert "uav 0 tex2d float table 1 64 channels 4 typed_load\n" in manifest, manifest

        for mode in (positive, "texture-store"):
            got, result = run(work, consumer, env, mode, layout)
            assert got == expected and lines(result, "Dispatch(2, 1, 1) translated"), (mode, result.stderr[-3000:])
            clean(result)
        got, result = run(work, consumer, env, "texture-store-none", layout)
        assert got == untouched and not lines(result, "Dispatch("), result.stderr[-3000:]
        got, result = run(work, consumer, env, "texture-store-uint", layout)
        refusal = "Dispatch(2, 1, 1) refused: a typed image load and store requires a matching RGBA16_FLOAT 2D UAV"
        assert got == untouched and len(lines(result, refusal)) == 1, result.stderr[-3000:]
        print("Direct and compact RGBA16_FLOAT UAVs copied blue to red in 16 texels; no-dispatch and UINT stayed untouched")


if __name__ == "__main__":
    if len(sys.argv) == 3:
        controls(*sys.argv[1:])
    else:
        gpu(*sys.argv[1:])
