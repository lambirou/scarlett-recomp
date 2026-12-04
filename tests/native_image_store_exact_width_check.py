"""Compile source-built gfx1013 image stores and exercise the startup Dispatch binder."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from native_direct_container_check import words
from startup_compute_dispatch_check import lines
from startup_compute_dispatch_texture_check import clean, run
from startup_compute_image_store_check import ARRAY_END, ARRAY_PROLOGUE, ARRAY_SLICE, RSRC2
from startup_compute_request_check import DATA, STATE_B, prepare, runtime_key
from startup_compute_translate_check import state_a
from startup_gfx2hlsl_compute_check import root_blob


CASES = {
    "r": (1, 1, "tex2d", 1),
    "rg": (3, 1, "tex2d", 2),
    "rgb": (7, 1, "tex2d", 1),
    "array": (7, 5, "tex2da", 1),
    "volume": (7, 2, "tex3d", 1),
    "many-d16": (1, 5, "tex2da", 1),
    "rgba": (7, 1, "tex2d", 1),
    "sparse": (9, 1, "tex2d", 1),
}
OPCODE_REFUSAL = "direct image opcode or descriptor modifiers"
CHANNEL_REFUSAL = "an exact-width image store requires a matching output texture channel count"
MANY_D16_VALUES = tuple(0x3C00 + i * 0x40 for i in range(9))


def program(mask, dimension, values=(0x3F800000, 0x40000000, 0x40800000)):
    # ARRAY_PROLOGUE loads the image descriptor from table 1 + 64 into s[24:31].
    # v8 = 4 * group_id.x + local_id.x, v9 = 2 * group_id.y + local_id.y.
    # v10 = 1 for array/volume. EXEC explicitly selects the even lanes of each 4x2 group.
    data = []
    for i in range(mask.bit_count()):
        data.extend((0x7E1C02FF + (i << 17), values[i]))  # v_mov_b32 v14+i, literal
    store = words(0xF0201000 | (mask << 8) | (dimension << 3), 0x00060E08)
    return (ARRAY_PROLOGUE + ARRAY_SLICE[1] + words(0xBF8CC07F) + words(*data)
            + words(0xBEFE03FF, 0x55) + store + ARRAY_END)


def many_d16_program():
    # Each UAV exposes one physical array slice, addressed as relative slice zero.
    # Reuse the descriptor SGPRs with a different fixed table offset for every store.
    code = bytearray(ARRAY_PROLOGUE + words(0x7E140280, 0xBEFE03FF, 0x55))
    for slot, low in enumerate(MANY_D16_VALUES):
        if slot:
            code.extend(words(0xF40C0606, 0xFA000000 | (64 + slot * 32)))
        packed = (0xC200 + slot) << 16 | low  # The signed upper half must never reach the scalar view.
        code.extend(words(0xBF8CC07F, 0x7E1C02FF, packed, 0xF0200128, 0x80060E08))
    return bytes(code) + ARRAY_END


def check_uint_volume(directory, sdk, consumer, *, gated_base=False):
    directory.mkdir()
    _, env = prepare(directory)
    env.update(X2W_D3D12_LIST_NOOP="1", X2W_D3D12_DEBUG="1", X2W_TEST_DISPATCH_HARDWARE="1",
               X2W_NATIVE_SHADERS=str(sdk), X2W_NATIVE_SHADERS_ONLY="1", X2W_TEST_NATIVE_COMPUTE_WAIT="1",
               X2W_TEST_COMPUTE_ROOT=str(directory / "compute_root"))
    root = root_blob(3, table_range=True)
    code = program(15, 2, (0x44, 1, 2, 0))
    state = state_a((4, 2, 1), RSRC2)
    (directory / "compute_root").write_bytes(root)
    (directory / "program").write_bytes(code)
    (directory / "data").write_bytes(DATA)
    (directory / "state").write_bytes(state)
    if gated_base:
        for variable in ("X2W_TEST_NATIVE_COMPUTE_GATE", "X2W_TEST_NATIVE_COMPUTE_DELAY_MS"):
            env.pop(variable, None)

        def key(shader):
            desc = struct.pack("<12Q", 0, 0, len(state), 0, len(STATE_B), 0,
                               len(shader), 0, len(DATA), 0, 0, 11)
            return f"{runtime_key(shader, DATA, root, desc, state, STATE_B):016x}"

        unrelated = directory / "unrelated-program"
        unrelated_code = program(15, 2, (0x45, 1, 2, 0))
        unrelated.write_bytes(unrelated_code)
        main_key, unrelated_key = key(code), key(unrelated_code)
        assert main_key != unrelated_key
        # Prewarm both base requests at slot 67 creation. The consumer lets
        # the exact-store shader finish before installing the base gate.
        env.update(X2W_COPIED_OBJECT_UAV_KEY=main_key, X2W_NATIVE_COMPUTE_RAW_HEAP_KEYS=unrelated_key,
                   X2W_TEST_UINT_VARIANT_BASE_PROGRAM=str(unrelated))
    mode = "texture-exact-uint-volume"
    initial = [0x30000000 + i for i in range(6 * 32 * 8)]
    expected = initial.copy()
    for y in range(2):
        for x in (0, 2, 4, 6):
            expected[(2 * 8 + y) * 32 + x] = 0x44
    got, result = run(directory, consumer, env, mode, f"<{len(expected)}I")
    if gated_base and lines(result, f"compute pipeline {main_key} not translated natively: the adapter has no 32-lane waves"):
        assert got == initial, result.stderr
        print("hardware uint volume: adapter has no 32-lane waves")
        return 77
    assert got == expected, (result.stderr, got[:16])
    assert lines(result, "compiled variant for 1 R32_UINT outputs"), result.stderr
    assert lines(result, "Dispatch(2, 1, 1) translated"), result.stderr
    clean(result)
    if gated_base:
        assert lines(result, f"x2w-draw compute request {unrelated_key} published"), result.stderr
        assert lines(result, f"x2w-draw compute pipeline {unrelated_key} translated natively:"), result.stderr
        assert "R32_UINT readback finished while the unrelated base translation was gated" in result.stdout, result.stdout
    print("hardware uint volume: typed runtime variant writes integer 68 and preserves other texels")
    return 0


def check(directory, cli, sdk, consumer, adapter, case):
    if case == "uint-variant-lane":
        assert adapter == "hardware"
        return check_uint_volume(directory / case, sdk, consumer, gated_base=True)
    mask, dimension, view, texel_words = CASES[case]
    many_d16 = case == "many-d16"
    cache, env = prepare(directory)
    env.update(X2W_D3D12_LIST_NOOP="1", X2W_D3D12_DEBUG="1",
               X2W_TEST_COMPUTE_ROOT=str(directory / "compute_root"))
    env.pop("X2W_NATIVE_SHADERS", None)
    env.pop("X2W_TEST_DISPATCH_HARDWARE", None)
    if adapter == "hardware":
        env["X2W_TEST_DISPATCH_HARDWARE"] = "1"
    (directory / "compute_root").write_bytes(root_blob(3, table_range=True))
    (directory / "program").write_bytes(many_d16_program() if many_d16 else program(mask, dimension))
    (directory / "data").write_bytes(DATA)
    (directory / "state").write_bytes(state_a((4, 2, 1), RSRC2))

    # Each mip under test is 32x8. Array/volume use six slices and a view starting
    # at slice 1, so the shader's relative coordinate 1 writes physical slice 2.
    layers = len(MANY_D16_VALUES) if many_d16 else 6 if dimension != 1 else 1
    sentinel = 0x5000 if many_d16 else 0x30000000
    initial = [sentinel + i for i in range(layers * 32 * 8 * texel_words)]
    mode = "texture-exact-" + ("rgba" if case == "sparse" else case)
    layout = f"<{len(initial)}{'H' if many_d16 else 'I'}"
    got, result = run(directory, consumer, env, mode, layout)
    assert got == initial and lines(result, "Dispatch(2, 1, 1) refused: no translation"), result.stderr
    key = lines(result, "x2w-draw compute request")[0].split()[3]
    compiled = subprocess.run([cli, sdk, directory / "compiler-cache", "gfx1013-direct-cs@0",
                               "--requests", cache, cache], capture_output=True, text=True, timeout=30)
    diagnostic = compiled.stdout + compiled.stderr
    manifest = cache / f"{key}.txt"
    if case == "sparse":
        assert compiled.returncode and OPCODE_REFUSAL in diagnostic and not manifest.exists(), diagnostic
        print(diagnostic, end="")
        return 0
    assert compiled.returncode == 0 and manifest.is_file(), diagnostic
    bindings = [line for line in manifest.read_text().splitlines() if line.startswith("uav ")]
    outputs = range(layers if many_d16 else 1)
    assert bindings == [f"uav {i} {view} float table 1 {64 + 32 * i} channels {mask.bit_count()}"
                        for i in outputs], bindings

    expected = initial.copy()
    if many_d16:
        for layer, value in enumerate(MANY_D16_VALUES):
            for y in range(2):
                for x in (0, 2, 4, 6):
                    expected[(layer * 8 + y) * 32 + x] = value
    elif case != "rgba":
        # Packed unsigned floats for (1, 2, 4), with 6/6/5 mantissa bits.
        packed = 0x3C0 | (0x400 << 11) | (0x220 << 22)
        values = {"r": [0x3F800000], "rg": [0x3F800000, 0x40000000]}.get(case, [packed])
        for y in range(2):
            for x in (0, 2, 4, 6):  # two X groups, local lanes 0, 2, 4 and 6 in each group
                i = (((2 if layers > 1 else 0) * 8 + y) * 32 + x) * texel_words
                expected[i:i + texel_words] = values

    # Native translation first with the published manifest removed (no fallback), so an
    # adapter without 32-lane waves reports the capability skip before any PSO is made;
    # then bind solely from the restored manifest.
    published = manifest.read_bytes()
    for native in (True, False):
        if native:
            manifest.unlink()
            env["X2W_NATIVE_SHADERS"] = sdk
        else:
            manifest.write_bytes(published)
            env.pop("X2W_NATIVE_SHADERS", None)
        got, result = run(directory, consumer, env, mode, layout)
        if native and lines(result, "not translated natively: the adapter has no 32-lane waves"):
            assert got == initial, result.stderr
            return 77
        assert got == expected, (case, native, result.stderr,
                                 next(i for i, (actual, want) in enumerate(zip(got, expected)) if actual != want))
        if native:
            assert lines(result, "translated natively:"), result.stderr
        if case == "rgba":
            assert lines(result, f"Dispatch(2, 1, 1) refused: {CHANNEL_REFUSAL}"), result.stderr
        else:
            assert lines(result, "Dispatch(2, 1, 1) translated"), result.stderr
            clean(result)
    unit = "halfwords" if many_d16 else "words"
    print(f"{adapter} {case}: checked all {len(initial)} {unit} through both binders")
    if adapter == "hardware" and case == "volume":
        check_uint_volume(directory / "uint-volume", sdk, consumer)
    return 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        sys.exit(check(Path(temp), *sys.argv[1:]))
