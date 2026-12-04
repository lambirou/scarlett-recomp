"""Check that only a closed selector split publishes alternative texture output arms."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from native_compute_clear_check import write_request
from startup_compute_dispatch_check import lines
from startup_compute_dispatch_texture_check import clean, run
from startup_compute_image_store_check import ARRAY_DATA, ARRAY_PROLOGUE, RSRC2
from startup_compute_request_check import DATA, prepare
from startup_compute_translate_check import state_a


def program(case):
    # Table 1 contains the selector SRV and four texture UAVs. The texture
    # stores share v8:v9 coordinates and use v14 onwards for their payload.
    words = [word for (word,) in struct.iter_unpack("<I", ARRAY_PROLOGUE + ARRAY_DATA)]
    words += [
        0xF4080806, 0xFA000000,  # s_load_dwordx4 s[32:35], s[12:13], 0
        0xBF8CC07F,              # s_waitcnt lgkmcnt(0)
        0xF42002D0, 0xFA000018,  # s_buffer_load_dword s11, s[32:35], 0x18
        0xBF8CC07F,              # s_waitcnt lgkmcnt(0)
        0xBF00800B,              # s_cmp_eq_i32 s11, 0
    ]
    split = len(words)
    words += [
        0,                       # s_cbranch_scc0 packed
        0xF40C0A06, 0xFA000060,  # s_load_dwordx8 s[40:47], s[12:13], 96
        0xBF8CC07F,
        0xF0201708, 0x00060E08,  # image_store dmask 7 to table +64
        0xF0201708, 0x000A0E08,  # image_store dmask 7 to table +96
    ]
    jump = len(words)
    words += [0]                 # s_branch end
    packed = len(words)
    words += [
        0xF40C0606, 0xFA000080,  # s_load_dwordx8 s[24:31], s[12:13], 128
        0xF40C0A06, 0xFA0000A0,  # s_load_dwordx8 s[40:47], s[12:13], 160
        0x7E1E030E,              # v_mov_b32 v15, v14
        0x7E20030E,              # v_mov_b32 v16, v14
        0x7E22030E,              # v_mov_b32 v17, v14
        0xBF8CC07F,
        0xF0201F08, 0x00060E08,  # image_store dmask 15 to table +128
        0xF0201F08, 0x000A0E08,  # image_store dmask 15 to table +160
    ]
    if case == "extra-store":
        words += [0xF0201F08, 0x000A0E08]
    if case == "non-replicated":
        words[packed + 5] = 0x7E20030F  # v_mov_b32 v16, v15
    if case == "interior-branch":
        words.insert(packed + 4, 0xBF840000)  # s_cbranch_scc0 to its own fallthrough
    if case == "literal-comparison":
        words[split - 1] = 0xBF00810B  # s_cmp_eq_i32 s11, 1
    if case == "slow-wait":
        words[split - 2] = 0xBF8CE07F  # lgkmcnt(32), not a completion wait
    words[split] = (0xBF850000 if case == "swapped-scc" else 0xBF840000) | (packed - split - 1)
    words[jump] = 0xBF820000 | (len(words) - jump - 1)
    return words + [0xBF810000]   # s_endpgm


def write_root(root, sdk):
    layout = root.with_suffix(".hlsl")
    layout.write_text('#define ROOT "RootConstants(num32BitConstants=3, b0), '
                      'DescriptorTable(SRV(t0, numDescriptors=1, offset=0), '
                      'UAV(u0, numDescriptors=4, offset=2))"\n')
    subprocess.run([Path(sdk) / "dxc.exe", "-T", "rootsig_1_1", "-E", "ROOT",
                    "-Fo", root, layout], check=True)


def main(cli, sdk):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        root = work / "root.bin"
        write_root(root, sdk)
        cache = work / "cache"
        state = state_a((4, 2, 1), RSRC2)

        def compile_manifest(request, output, marker, warm=False):
            result = subprocess.run([cli, sdk, cache, "--dump-ir", "gfx1013-direct-cs@0",
                                     "--requests", request, output], capture_output=True, text=True, timeout=40)
            assert result.returncode == 0, (request, result.stdout, result.stderr)
            if warm:
                assert "frontend_cache_hit=1" in result.stdout or "cache_hit_ms=" in result.stdout, result.stdout
            return (output / f"{marker.stem.removeprefix('req_')}.txt").read_text()

        for case in ("valid", "valid-uint", "swapped-scc", "literal-comparison", "slow-wait",
                     "extra-store", "non-replicated", "interior-branch"):
            trace = work / case
            trace.mkdir()
            marker = write_request(trace, program(case), root.read_bytes(), state)
            if case == "valid-uint":
                marker.with_suffix(".uav_views").write_text("uint-uav1\n1 128 1\n1 160 1\n")
            manifest = compile_manifest(trace, trace, marker)
            if not case.startswith("valid"):
                assert "uav_alt " not in manifest, (case, manifest)
                continue
            assert "uav_alt 0 1 2 3\n" in manifest, manifest
            assert "srv 0 buf table 1 0\n" in manifest, manifest
            assert "uav 0 tex2d float table 1 64 channels 3\n" in manifest, manifest
            assert "uav 1 tex2d float table 1 96 channels 3\n" in manifest, manifest
            kind, channels = ("uint", 1) if case == "valid-uint" else ("float", 4)
            qualifier = " bits_store" if case == "valid-uint" else ""
            assert f"uav 2 tex2d {kind} table 1 128 channels {channels}{qualifier}\n" in manifest, manifest
            assert f"uav 3 tex2d {kind} table 1 160 channels {channels}{qualifier}\n" in manifest, manifest
            warm = work / f"{case}-warm"
            warm.mkdir()
            assert compile_manifest(trace, warm, marker, warm=True) == manifest
    print("Alternate float3 and packed arms survive cache reload. Six shape controls remain unqualified.")


def runtime(consumer, sdk, adapter):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        _, env = prepare(work)
        root = work / "compute_root"
        write_root(root, sdk)
        env.update(X2W_D3D12_LIST_NOOP="1", X2W_D3D12_DEBUG="1", X2W_NATIVE_SHADERS=str(sdk),
                   X2W_NATIVE_SHADERS_ONLY="1", X2W_TEST_COMPUTE_ROOT=str(root))
        if adapter == "hardware":
            env["X2W_TEST_DISPATCH_HARDWARE"] = "1"
        else:
            env.pop("X2W_TEST_DISPATCH_HARDWARE", None)
        shader = program("valid")
        (work / "program").write_bytes(struct.pack(f"<{len(shader)}I", *shader))
        (work / "state").write_bytes(state_a((4, 2, 1), RSRC2))
        (work / "data").write_bytes(DATA)

        initial, written = [], []
        for mip, (width, height) in enumerate(((32, 8), (16, 4))):
            start = len(initial)
            initial += [0x30000000 + mip * 0x400 + i for i in range(width * height)]
            written += initial[start:]
            for y in range(2):
                for x in range(8):
                    written[start + width * y + x] = 0x3F400000  # The raw packed bits of the fixture's 0.75 value.
        layout = f"<{len(initial)}I"
        for suffix, expected in (("", written), ("-zero", initial), ("-bad-alias", initial)):
            got, result = run(work, consumer, env, "texture-exact-alt-uint" + suffix, layout)
            if lines(result, "the adapter has no 32-lane waves") or lines(result, "the adapter reports shader model below 6.6"):
                assert got == initial, result.stderr[-3000:]
                print(f"{adapter}: native alternate output adapter capability unavailable")
                return 77
            assert lines(result, "compiled variant for 2 R32_UINT outputs"), result.stderr[-3000:]
            assert got == expected, (suffix, next(i for i, (a, b) in enumerate(zip(got, expected)) if a != b),
                                     result.stderr[-3000:])
            if suffix == "-bad-alias":
                assert len(lines(result, "Dispatch(2, 1, 1) refused: an exact-width image store requires a matching output texture channel count")) == 1, \
                    result.stderr[-3000:]
                assert not lines(result, "Dispatch(2, 1, 1) translated"), result.stderr[-3000:]
            else:
                assert len(lines(result, "Dispatch(2, 1, 1) translated")) == 1, result.stderr[-3000:]
                clean(result)
        print(f"{adapter}: nonzero selector wrote both R32_UINT mips, zero preserved both, malformed aliases refused")
        return 0


if __name__ == "__main__":
    if sys.argv[1:2] == ["--runtime"]:
        sys.exit(runtime(*sys.argv[2:]))
    main(*sys.argv[1:])
