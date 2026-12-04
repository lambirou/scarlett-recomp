# Optional texture staging and upload recovery under memory pressure

`X2W_D3D12_DEFER_ADDRESS_SRV=1` lets slot 70 publish eligible title-backed
buffer SRVs as logical address ranges in either descriptor call mode.
Real placed and shared buffer backings still take precedence.
Translated draws snapshot the needed range into their recording. Selected
compute heaps can pin the mapping generation or refresh a private D3D12
mirror at submission. These are the same binding paths used when the view
has a committed upload copy. The retained window metadata and the native
resources used for a recording have separate lifetimes.

The budget line distinguishes eager slot 70 uploads from logical windows.
The latter report the bytes covered by the ranges. Upload rings, compute
mirrors and linear-buffer staging account for their actual allocations
separately.

Raw compute binding queries eligible full-page XMem aliases in batches of up
to 64 under the mapping lock. It also batches exact single-page ranges for
views that lack a reusable page lease. The recorder checks each alias for a
desktop owner and checks the CPU readability of the selected range. Submission
validates the selected lease or mirror's source again. An unavailable batch
query and ranges crossing a page boundary use the single-range checks.

On the RTX 4060 Laptop and WARP, `startup_address_buffer_srv` verifies the
same 64 pixels with and without deferral. In its 64-window publication
burst, the eager path committed at least 4 MiB. The deferred path reported
no eager upload allocation. The fixture exercises raw and structured
views at aligned and unaligned addresses, including descriptor updates
after a rejected publication. On the RTX 4060 Laptop the mapped compute
fixture also read back both XMem mapping generations with deferral enabled
and no eager slot 70 upload. WARP's native mapped-heap subcase skipped
because the adapter does not provide the required 32-lane waves.

The `startup_mesh86_indexed_raw` comparison publishes the same 64 KiB
window through a title-backed descriptor heap with deferral off and on.
Both direct material descriptors and heap references paint the same eight
pixels after the CPU changes the window following publication. A later GPU
placement over the window leaves the target clear in both modes. On the RTX
4060 Laptop and WARP, each deferred case avoids the 64 KiB eager allocation.
The recording's upload snapshot still supplies the shader reads.

The native Mesh86 dynamic texture table and the cached Texture1D map keep
ready textures bound. Before staging a new texture they sample DXGI local
and non-local budgets and the amount of commit available to the process. A
texture that cannot fit stays a dimension-correct null in that draw and can
be tried again in a later frame. Explicit texture bindings retain their
normal validation.
When Mesh86 has material feedback, it reserves space for those candidates
within its current 32 MiB and 64-candidate staging limit. The local, shared
and commit limits continue to apply to these uploads.

Both native maps use a directory of DWORD offsets into 256-slot pages. Each
32-slot block stores an occupancy mask and the offset of its packed records.
The shader counts earlier set bits to find a record. A mesh record contains
the Texture1D descriptor index and three metadata words. A pixel record
contains Texture2D and Texture2DArray indices. Unmapped and out-of-range
slots resolve to typed-null records. The shader cache hashes the generated
DXIL IR. The first few draws report packed and dense upload sizes in
`x2w-mesh86 slot map bytes`, with `pixelPagedBytes` giving the former
full-page layout size for the same descriptors.

Mesh86 can share each uploaded map across recordings when its generated shader
indices are identical. The mesh and pixel caches each retain up to four maps
and 16 MiB of mapped payload on the active device. The allocator retains a
reference for every recording that binds the resource until that recording's
queue fences pass. A cache eviction therefore leaves recorded contents
intact. If an immutable upload allocation fails, the original upload arena
handles the draw. Runtime counters report bytes written and reused by map type.

The DXGI reserve in each reported segment is the smaller of 10% of its budget
and the larger of 768 MiB or 5% of its budget. The host commit reserve is the
smaller of 2 GiB and one sixteenth of the reported commit limit. The per-frame
limit also bounds upload work to 32 MiB and 64 candidates. The admission
charge uses the padded desktop upload footprints and counts a new default-heap
allocation against both the local budget and the available commit. An absent
DXGI segment budget is treated as unknown. Windows documents the distinction
between process and system commit in [MEMORYSTATUSEX](https://learn.microsoft.com/en-us/windows/win32/api/sysinfoapi/ns-sysinfoapi-memorystatusex).

When a list's slot 148 upload allocation returns `E_OUTOFMEMORY`, the shim
looks for the smallest suitable page on the same device. The donor allocator
must have no attached recording and all tracked queues must be past its
fences. Transferring a page preserves both CPU and GPU addresses and requires
no new D3D12 allocation. If no page fits, the shim can still release idle
arenas and retry once. The log identifies a transferred page with
`x2w-render slot148 recycled an idle upload page`.
With memory-budget logging enabled, `x2w-render slot148 totals` attributes
requested payload bytes to the title, Mesh86's shim allocations, or mesh
probes. The cumulative totals measure allocation traffic over the run. The
`x2w-budget upload origins` line separately attributes allocations still
alive, including resources held by recordings. A recycled page keeps the tag
of the request that originally created it. Upload and snapshot rings and
Mesh86's immutable maps have separate tags, as do address-backed SRV copies,
title-created committed uploads and staging for linear-buffer refreshes.

A copied buffer adopted for reading can start with only the pages its SRVs
need. If a translated compute UAV later adopts the same backing for mixed
CPU and GPU writes, the submission first establishes a complete CPU baseline.
Earlier window refreshes remain ordered by their fences. Subsequent CPU
refreshes compare DWORDs so they leave unrelated GPU writes in place.
`startup_mesh86_material_backing_mixed_{warp,hardware}` checks the window
refresh, promotion and a four-byte delta beside a GPU-written word.

Each linear refresh upload page stays reserved until every packed copy
has been considered and the CPU has published its baseline. If any of
those copies reached the GPU, the page waits for the refresh queue's fence.
Above 128 MiB the pool trims proven-complete pages that have been idle for
at least two seconds, up to sixteen per second. `linear_staging_policy_check`
checks packed ownership, a failed signal and device removal.

A full staging pool can replace a completed buffer that is too small for
a new refresh. If a new UPLOAD allocation reports `E_OUTOFMEMORY`, the
pool releases up to sixteen completed buffers and retries once. Both paths
exclude unfinished and reserved buffers. `linear_buffer_backing_staging-resize`
fills a one-slot pool with a 64 KiB buffer before requesting 128 KiB.
`linear_buffer_backing_staging-oom` uses the same workload and fails the
second allocation once. Both check the GPU readback and that the new
128 KiB allocation is the only staging buffer left.
On WARP and RTX 4060 Laptop, the old one-slot path kept the 64 KiB
allocation and left both large reads stale. With recycling, all three
readbacks matched in each case. The allocation retry released 64 KiB and
left 128 KiB tracked. In the old two-allocation run without fault
injection, 192 KiB remained tracked after reading the same payloads.

```powershell
cmake --build --preset dev --target startup_texture_staging_budget startup_slot148_acceptance startup_indirect_draw_indexed startup_resource_retire_title
ctest --preset dev --no-tests=error -j 1 --output-on-failure -R '^(startup_texture_staging_budget|startup_(upload_pressure|mesh86_texture_pressure|indirect_mesh_cache_texture_map|slot148_acceptance_nodebug|mesh86_indexed_raw|mesh86_committed_root_probe|indirect_mesh_cache_heap(_wide)?)_(warp|hardware)|startup_resource_retire_title_(warp|hardware)_debug0)$'
```

The budget fixture checks the independent pressure sources and recovery after
sampling a new frame. Its one-million-slot benchmark populated 257 pages.
Map construction and copy on the host decreased from 2.236 ms to 0.445 ms
(median of nine iterations), with 8,388,616 and 561,152 bytes respectively.
These numbers measure the map itself. The Mesh86 fixture forces commit pressure on the
synthetic texture-map draw. The ready SRV still reads red and the cold,
address-backed SRV reads the green fallback. The normal run reads red from
both. The upload fixture first forces an allocation failure while an old copy
waits on a gate. No upload page is released. Once its fence completes, the
same failure transfers exactly one old page to the new recording without
changing tracked upload bytes. The two recordings read distinct payloads
through the GPU, including the closed recording that was still attached.

The CPU fixture also alternates two 5,400,640-byte maps across 24 synthetic
draws. Reusing the immutable payload reduced writes from 129,615,360 to
10,801,280 bytes and median map write time from 32.076 ms to 2.408 ms on this
host. It checks that changing a slot's value prevents reuse and that an evicted
map's contents remain readable while a recording holds its backing. The
benchmark uses host memory in place of D3D12 upload buffers and measures map
writes.

The pressure fixtures passed in a Release working tree on Windows 11 build
26300.9974 with WARP and an NVIDIA GeForce RTX 4060 Laptop GPU (driver 616.56).
The D3D12 debug layer was enabled for the pressure fixtures. The forced
pressure runs recorded host-commit deferral and one recycled upload page on
each adapter.
