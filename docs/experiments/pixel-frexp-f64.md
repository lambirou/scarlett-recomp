# VOP3 binary64 frexp in the pixel AOT path

The gfx1013 and gfx1030 reference lists carried `VOP3 v_frexp_exp_i32_f64_e64` and
`VOP3 v_frexp_mant_f64_e64` without a passing pixel fixture. The direct-compute path already lowered the same two
instructions in #3634 (merged), with `tests/native_frexp_f64_check.py`; this change reuses that bit-level model in
`tools/pixel_aot.py` instead of adding a second semantic implementation.

## Semantics

Both forms split the source into the raw low and high words and use 32-bit integer arithmetic only. There is no
HLSL `double`, no 64-bit integer type and no floating-point comparison.

- Zero, infinity and NaN return exponent 0 and pass the mantissa words unchanged. The pixel path refuses every
  source modifier, so the unchanged words are the input words.
- A normal gives `exp - 1022` and a mantissa with biased exponent 1022 (`0x3FE00000`).
- A subnormal uses the same six-step shift search as `v_ldexp_f64`, with thresholds
  `{32: mh == 0 && ml < 2097152, 16: mh < 32, 8: mh < 8192, 4: mh < 131072, 2: mh < 524288, 1: mh < 1048576}`,
  giving `1 - steps - 1022 = (53 - steps) - 1074`.
- `v_frexp_exp_i32_f64_e64` writes one 32-bit VGPR; `v255` is allowed. `v_frexp_mant_f64_e64` writes a VGPR pair;
  `v[254:255]` is the largest accepted pair, and `v255` is refused as its start.
- Sources are a consecutive VGPR pair up to `v[254:255]` or an even-aligned SGPR pair up to `s[104:105]`, matching
  the existing pixel binary64 comparison rules. Literals, inline constants, source modifiers, `clamp`, `omod`,
  `op_sel`, DPP/SDWA spellings, an outstanding sample destination, a pending scalar load and a non-entry mask are
  refused. The forms need the declared binary64 denormal-preserving entry state.

The VOP1 `_e32` spellings remain outside this change and are not covered; the two VOP3 rows are the contribution.

## Fixtures

`tests/pixel_aot_check.py controls-frexp-f64` runs the source-built controls without DXC or a GPU. The model covers
signed zero, infinities, quiet/signaling NaNs with payloads, every normalization step (`k=32, 16, 8, 4, 2, 1`), the
`2097151`/`2097152`/`2097153` k=32 boundary, the smallest normals, `MAX_SUB`, `DBL_MAX`, several normal exponents
and both signs. It cross-checks the bit model against Python's `math.frexp` and kills eleven model mutations
(`bias1023`, `sub1`, `k32`, `k4`, `mant1023`, `nan_canon`, `no_keep`, `mask`, `lo_drop`, `zero_mant`, `swapped`).
The controls also pin the exact helper call text, the `v255` exponent destination, the `v[254:255]` mantissa pair, a
reader of each result, and every refusal above.

`tests/pixel_aot_check.py draw-frexp-f64 <dxc> <offscreen_check> warp|hardware` compiles the two shaders and compares
the exact result words through the lossless integer target. Each case carries two doubles in constant words 3 to 6;
the exponent shader returns the exponent of both values from an SGPR pair and a VGPR pair, and the mantissa shader
returns both words of both values. Four helper mutations must report `pixel_mismatch`: the unbiased exponent
(`- 1023`), a lost normalizer step (the `k=4` shift removed), a modified zero mantissa, and swapped source words.
The compiled DXIL is checked for `double`, `i64` and `fcmp` outside the target datalayout line.

```powershell
python -B tests/pixel_aot_check.py controls-frexp-f64
python -B tests/pixel_aot_check.py draw-frexp-f64 <dxc.exe> <offscreen_check.exe> warp
python -B tests/pixel_aot_check.py draw-frexp-f64 <dxc.exe> <offscreen_check.exe> hardware
ctest --preset dev --no-tests=error -R '^pixel_aot_frexp_f64_' -V
```

## Measurement

On 2026-11-30, both draw modes passed:

- WARP: Microsoft Basic Render Driver, driver 10.0.26100.10068, Windows 11 build 26300, debug layer unavailable.
- Hardware: AMD Radeon RX 9060 XT (vendor 1002, device 7590), driver 32.0.32029.2010, Windows 11 build 26300,
  debug layer unavailable. The renderer reported 4096 pixels and `max_absolute_error=0`.

The WARP and hardware runs are desktop-adapter evidence for the lowering; they are not console gfx1013/gfx1030
measurements. The records contain exactly `v_frexp_exp_i32_f64_e64` and `v_frexp_mant_f64_e64` among the new forms.
Against the records present in the workspace, the covered totals moved from 1480 to 1482 for gfx1013 and from 1471
to 1473 for gfx1030: one row per architecture for each of the two forms.
