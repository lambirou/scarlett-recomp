# GDK shader corpus

tools/gdk_shader_corpus.py compiles original HLSL with the GXDK Scarlett dxc,
retargets the Xbox container with tools/dxil_retarget.py, and records the
source and container SHA-256 values. The HLSL sources are versioned; the .cso
files and the corpus manifest stay outside the repository.

The commands below expect `$gdk` to point at your local out-of-repo GDK
extraction. Keep that directory outside the repository.

    python -B tests/gdk_shader_corpus_check.py
    $gdk = '<out-of-repo GDK root>'
    python -B tools/gdk_shader_corpus.py build --gdk-root "$gdk\gdk-ref\261000\gxdk\Microsoft GDK\261000" --corpus tests\gdk\shaders --out "$gdk\gdk-oracle\knowledge\shaders\corpus"
    python -B tools/gdk_shader_corpus.py verify --manifest "$gdk\gdk-oracle\knowledge\shaders\corpus\corpus.json"

`--dxc` also accepts the GDK `xdxc.exe` wrapper. For a compute source,
`xdxc -noprecompile` keeps the ordinary DXIL part and adds one `ACCC` part
containing the ACO compute-PSO payload. The retarget validates the bounded
`FSPX` directory, preserves the complete `ACCC` payload byte for byte, and
records its section layout under `accc` in the retarget report and corpus
manifest. A wrong magic or
version, a section count outside 1 through 64, an inconsistent declared size,
an out-of-bounds or overlapping section, a missing or short tag-6 code section,
and `ACCC` on a non-compute DXIL program are refused with an explicit message.
The validator reads the framing only and never executes the ACO program. DXIL
validation, signing and D3D12 pipeline creation use a container view with the
`ACCC` part removed, because the desktop validator and D3D12 WARP reject that
custom FourCC. The signed view is kept separate from the archive written to
the requested output. That archive retains the original `ACCC` payload and a
zero DXBC digest. Reports mark it `signed: false` and `desktop_ready: false`,
while `signed_view: true` and `signing_scope: "dxil-view"` describe the DXIL
view. The saved-artifact record names the source of the validation. A
compute-catalogue export uses the signed DXIL view, so its `.dxil` entry omits
the Xbox-only `ACCC` part.

Measured on 28 November 2026 with dxcompiler_xs 1.8, build
2610.2608.12522.14643:

| Case | Profile | Xbox bytes | Desktop bytes | Triple |
|---|---|---:|---:|---|
| wave64_ballot_ps | ps_6_0 | 4,316 | 4,152 | dxil-ms-xb2 -> dxil-ms-dx |
| root_constants_vs | vs_6_0 | 3,972 | 3,804 | dxil-ms-xb2 -> dxil-ms-dx |
| image_sample_c_lz_ps | ps_6_0 | 3,912 | 3,756 | dxil-ms-xb2 -> dxil-ms-dx |
| packed_types_cs | cs_6_0 | 3,224 | 3,068 | dxil-ms-xb2 -> dxil-ms-dx |
| derivatives_ps | ps_6_0 | 3,204 | 3,048 | dxil-ms-xb2 -> dxil-ms-dx |
| mesh_ngg_ms | ms_6_5 | 3,104 | 2,944 | dxil-ms-xb2 -> dxil-ms-dx |

All six cases compiled, retargeted and verified. The retarget removed the
xbox.compiler.options named metadata in every case. The sources cover wave
ballot and lane access, a root signature with one constant buffer, a
comparison sample at level zero, packed 16-bit fields in compute, implicit
derivatives and fwidth, and a fixed three-vertex mesh shader.

On 3 December 2026, a synthetic `cs_6_0` source containing one structured
buffer store was compiled with `xdxc -noprecompile`. The 3,840-byte Xbox
container held nine parts: `SFI0`, `ISG1`, `OSG1`, `PSV0`, `RTS0`, `STAT`,
`HASH`, `DXIL` and `ACCC`. The `ACCC` payload was 672 bytes with four `FSPX`
sections: packet, PSO metadata, compute code and compute metadata. Retargeting
produced a 3,684-byte desktop container, changed the DXIL triple from
`dxil-ms-xb2` to `dxil-ms-dx`, and preserved the 672-byte `ACCC` payload exactly.
This checks container translation; no desktop adapter executed that synthetic
shader.

The same container was passed through `root_probe --sign`. Container and module
validation both returned `0x00000000` on the signed view without `ACCC`, and
WARP created the compute pipeline with `0x00000000`. Submitting the complete
container with `ACCC` present returned `0x80070057`. The saved archive retained
the original 672-byte `ACCC` payload and a zero DXBC digest. Its report carried
`signed: false`, `digest: null`, `signed_view: true`, `signing_scope:
"dxil-view"` and `desktop_ready: false` in the `saved_artifact` record. CLI and
PE-mode reports use the same split. `signed_count` counts signed saved archives.
`signed_view_count` counts signed DXIL views. A preserved `ACCC` archive adds to
the latter and contributes zero to the former. PE reports also keep
`saved_artifact_validated_count` and `desktop_ready_count` at zero for that
archive.

The check runs on Linux without dxc and covers case loading, hashing, manifest
verification, triple checks and the missing-dxc skip. build returns 77 when
dxc is absent.

Limits: a retargeted container is not a GPU execution result. The corpus does
not prove that a desktop driver accepts the mesh or pixel pipeline, and it does
not cover game shaders. It records the compiler version, the source SHA-256,
the container sizes and the metadata the retarget removed. The mesh case is a
fixed topology and does not exercise NGG culling or amplification.
`ACCC` support covers the observed version-1 compute form only. Graphics
`ACGS` parts are not parsed here, and the validator does not interpret the ACO
code or metadata beyond the section boundaries needed to preserve them.
