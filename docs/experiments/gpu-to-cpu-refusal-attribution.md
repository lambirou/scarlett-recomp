# GPU-to-CPU refusal attribution

## Question

The GPU-to-CPU heartbeat introduced by #3716 kept one `dest_title_refusals` total. A local start-up
run on the AMD host ended with `dest_title_refusals 299486`, `copy_dest_title 0` and
`resolve_dest_title 0`. The first six detailed lines were all
`CopyBufferRegion skipped: title_backed_source`. Logging is capped after six lines, so those samples
did not explain the remaining total and did not prove that every refusal was source-caused.

The added census separates the operation that refused from the named cause. In particular,
`title_backed_source` means the source could not be refreshed. `destination_has_title_memory` means a
query resolve could not write its title-backed destination. Either one may increment the old
destination-title total when the destination happens to carry title memory.

## Change

`GpuToCpuRefusalCounts` is a fixed 5 by 35 matrix in `src/startup_stubs/gpu_to_cpu_counters.h`. It is
indexed by `GpuToCpuOperation` and `GpuToCpuRefusalCause`. The new
`x2w_d3d12_gpu_to_cpu_refusal_snapshot` export returns the matrix. The earlier
`x2w_d3d12_gpu_to_cpu_snapshot` keeps its size and meaning.

The five-second heartbeat writes a second line with only non-zero operation and cause buckets. The
copy, texture-copy and query-resolve call sites record the exact refusal they return. Copy forwarding
and the pointer returned by `Map` are unchanged.

## Fixture

`startup_gpu_to_cpu_check <warp|hardware> refusal-attribution` creates destinations with title
memory and exercises all five operations. Its expected increments are:

| Operation | Cause | Count |
|---|---|---:|
| `CopyBufferRegion` | `title_backed_source` | 1 |
| `CopyBufferRegion` | `zero_size` | 1 |
| `CopyResource` | `title_backed_source` | 1 |
| `CopyTextureRegion` | `same_resource` | 1 |
| `ResolveSubresource` | `source_not_multisampled` | 1 |
| `ResolveQueryData` | `destination_has_title_memory` | 1 |

All six destinations carry title memory, so the old total still rises by six and remains zero on the
two forwarded-copy counters. This is the ambiguity the new matrix resolves. The
`refusal-misattribute` control expects a source refusal under the destination-title bucket and must
fail with `title_backed_source=1 destination_has_title_memory=0`.

## Results

Tested at base commit `4324d81f4` plus this change, Debug, MSVC 19.44, Windows 11 build 26300. WARP was
`10.0.26100.10068`. The hardware adapter was an AMD Radeon RX 9060 XT with driver `32.0.32029.2010`.

```powershell
.\tools\dev.ps1
cmake --preset dev
cmake --build --preset dev --target startup_gpu_to_cpu_line_check startup_gpu_to_cpu_check
ctest --preset dev --no-tests=error -j 1 -R '^startup_gpu_to_cpu' --output-on-failure
python -B tests/standin_exports_check.py
```

The GPU-to-CPU family passed 16 of 16 on WARP and the AMD adapter. The attribution run printed both
source and destination causes in one line, and both misattribution controls failed in the required
way. The related `startup_list_copy*` and `startup_list_queries*` family passed 17 of 17. The export
catalog check passed 483 cases with 6 of 6 mutations killed.

## Limit

The existing 299486 total was not replayed with this build. It therefore remains an old-run total
whose detailed samples were source-caused, not a newly attributed total. A later package run with
this heartbeat will provide the operation and cause breakdown for the full period.
