# Slot 86 pixel EXECZ and heap bindings

`compile_dxil ... gfx1013-mesh86-ps req_<key>.ps86 <desktop-ps.cso>` reads
the reflected pixel program and the D3D12 root signature in the corresponding
`req_<key>.root`. The root describes the guest user-data slots, including the
position of the primitive mask after the directly indexed heaps.

The pixel frontend lowers a forward `EXECZ` shortcut over a closed read-only
arm to a per-pixel branch. It verifies the reaching EXEC save and the matching
restore, keeps vector results from the lane's actual arm, and expires scalar
scratch that may have been skipped. The classifier accepts scalar buffer
reads and explicit-LOD texture reads inside the arm. A control-flow edge that
enters the arm independently or a write that clobbers the saved EXEC keeps the
original refusal. The fixture also checks a read-only arm following a scalar
loop.

The `s_and_saveexec_b64` that opens such an arm, with or without an ELSE
arm, may take its mask from a lane-mask expression. The expression can be
an "if not" (`s_xor_b64` with the inline constant -1, or `s_not_b64`) of
VCC or of a compare pair, or `s_and_b64`, `s_or_b64` or `s_andn2_b64` of two
such masks, also chained. Each operand must reach back to a plain `v_cmp_*`
in the same straight-line run as the SAVEEXEC, with no branch, branch target
or EXEC write in that run. Each pixel branches on its own bit of the
expression. The numeric pairs are unavailable after the operation.
`tests/native_pixel_saveexec_masks_check.py` draws each shape and checks the
refusals: XOR with 1 or with a 32-bit literal, an odd pair or VCC_HI, an
unproven or overwritten pair, a class compare, and control flow or an EXEC
write inside the run.

The native pixel frontend also recognizes the wave64 live-mask sequence
`v_cmpx_*_f32`, `s_andn2_b64 sK, sK, exec` and `s_cbranch_scc0` to a null
export. After WQM entry, `s_and_b64 exec, sC, sK` restores surviving exact
coverage when `sC` holds the saved entry mask. A move from a live mask saved
in WQM supports a lane-local export suffix. See
[native pixel live-mask kills](native-pixel-live-mask-kill.md) for the
coverage proof and draw fixtures.

The offline profile reports the binding requirements it uses:

- A raw buffer SRV at `t1, space1` maps texture heap slots to two physical
  indices per record, for Texture2D and Texture2DArray. A directory of DWORD
  offsets indexes 256-slot pages. Unmapped pages share the first page of
  typed nulls. [Pixel map benchmark](startup-memory-pressure.md)
- A sampler descriptor table at `s0, space1` holds 2048 entries. A fixed
  sampler load must be 16-byte aligned and select slot 0 through 2046.
  Slot 2047 remains the dynamic lookup's fallback.
- A raw SRV at `t<root parameter>, space2` supplies the original bytes of a
  guest descriptor table if the program reads image descriptor words 1
  through 3 as scalar shift or bitfield operands. The typed texture SRV
  has a separate binding.

The frontend also supports a matched packed FP16 interpolation pair when the
prologue selects round toward zero. Each signature row starts at a DWORD
boundary. The second interpolation pass consumes a widened signature value
and writes only its selected half of the guest VGPR. A later full-width read
requires both halves to be defined.

`gfx1013-mesh86-ps-quad` is an offline experiment for the helper-coverage
branch. It recognizes the horizontal sum and vertical exchange of the
helper bits that proves all four pixels in a quad agree on the condition.
The branch uses that quad's vote on desktop, so two quads that shared a
guest wave can choose different arms. The strict profile keeps its refusal
when it cannot preserve the guest wave vote.

The wave32 material filters track raster coverage and logical EXEC through
their control-flow joins. The first can skip a texture read on a uniform
condition. The second votes on the quad-expanded texture selection mask
before deciding whether the whole wave enters the material arm. On exit,
each arm contributes its updated coverage, and the saved logical EXEC is
intersected with the quads that still have covered pixels. The source-built
WQM fixture binds a patterned R32 texture and checks uniform bypass,
empty selections, lane-local texture tests, scalar kills, and empty-wave
exits. It also checks interpolation and a sampled texture after reconvergence.

The wave64 path shares the entry and fixed-texture coverage proofs. The
matching SGPR pairs keep both halves live through recognition. When two
lane tests enter the same explicit-load arm and restore the same logical
EXEC, each lane keeps the output of the arm it took. The fixture checks
both entries and rejects a mismatched saved mask. The mask cannot be
reused as ordinary scalar data after the restore.

For mesh stages, intersecting two wave-uniform comparison masks retains
their proof when both were computed under the same EXEC. A load from a
uniform descriptor can supply one of those scalar values inside a
wave-wide forward branch. The direct mesh checks include a varying-mask
control and both paths to a later export.

## Texture1D runtime validation

`mesh86_cache.py --prove-texture1d-map <dxc>` publishes a version 5 marker for
a desktop pair whose only additional resource binding is the mesh map at
`t0, space1`. It verifies that every direct heap index comes from word zero
of an aligned 16-byte record and that the resulting Texture1D SRV is used by
TextureLoad. The proof rejects reads of the other three words. The native
rendering path below uses the C++ translator's stage binding records for
mixed resources.

The runtime extends the mesh-visible root and compacts registered Texture1D
views into a private shader-visible heap. Address-backed views reuse the
linear console-layout upload path. It retains each draw's immutable map,
descriptor heap and textures until the command-list recording retires.
An empty slot selects a typed null. A raw hardware Texture1D descriptor
without a resolved view is refused. This profile builds a snapshot per draw.

The native mesh lowerer also accepts a full-mask D16 `image_load` through
this map. It reads a float or normalized Texture1D, rounds its four channels
to binary16, and packs RG and BA into two VGPRs. A scalar FP16 conversion may
define a new VGPR's low half. Later reads of its high half still require a
reaching definition.

The native mesh path supports explicit mip-zero D16 Texture2D sampling when
both heap records are proven. It takes the 2D index from the shared sparse
texture map at `t1, space1` and the fixed guest sampler from `s0, space1`.
The compiler matches each packed FP16 export to its signature row and the
unique unclaimed FP16 row before the next packed export's signature row.

The synthetic draw checks desktop PSO creation and reads back a triangle
using a resident Texture1D, an address-backed sRGB Texture1D with a padded
row, and a typed null.

```powershell
ctest --preset release --no-tests=error -R '^native_direct_container$' --output-on-failure
ctest --preset release --no-tests=error -j1 -R '^startup_indirect_mesh_cache_texture_map_(warp|hardware)$' --output-on-failure
```

## Native runtime bindings

With `X2W_NATIVE_MESH86=1` and `X2W_NATIVE_SHADERS` pointing to the DXC
directory, slot 86 derives the desktop root from the C++ MS and PS translation
of the guest request. DXIL assembly uses the normal C++ shader cache. Each
stage packs its recorded guest root constants into its own `b0`, so a guest
constant block at `b500` can feed both stages. `X2W_NATIVE_MESH86_QUAD=1`
enables the experimental pixel coverage branch for this runtime path.

The direct `DispatchMesh` (command-list slot 129) and indirect mesh paths resolve
material buffers and texture SRVs from the current
guest root tables, keep the typed mesh-buffer selector at its original heap
index, and copy the remapped texture slots into recording-owned tables.
Texture metadata uses the selected view's dimensions and relative mip levels.
Fixed PS samplers use static root samplers. The PS sampler table uses the
recording's snapshot of the bound guest sampler heap.

`X2W_D3D12_TRACE_DIRECT_MESH=1` samples the bound pipeline, group counts,
recording ID and queue submission. A material buffer refusal identifies the
stage, shader register, guest root parameter and byte offset, and gives the
first failed check. Explicit committed buffer SRVs use their registered D3D12
resource. Verified GPU-backed views can span more than 16 MiB up to the
desktop raw SRV limit.

Indexed raw loads in either stage use a reflected table SRV with a dword-aligned
record stride up to 2,048 bytes. The runtime checks the live buffer's stride
against the reflected stride and binds the complete record range as a raw SRV.
`ctest --preset dev --no-tests=error -R '^startup_mesh86_indexed_raw_' -V`
checks exact pixels with both native buffer descriptors and structured view
tokens, plus clear-only results for stride mismatches and missing backing.

An address-only table SRV can retain a CPU upload copy made when the view was
published. Mesh86 snapshots the current bytes when recording the draw, both
when the shader reads that table view and when a root SRV finds its synthetic
upload backing. It uses the fenced input snapshot pool and checks for live
resource overlaps. The direct-dispatch fixture publishes views with zero
coordinates, supplies a triangle before recording, and checks the rendered
pixels. The overlap control leaves the target clear.

`X2W_MESH86_MATERIAL_REFRESH=1` lets a placed buffer with separate desktop
backing follow CPU writes. A consuming submission refreshes that backing on
the internal copy queue and waits for the refresh fence. The first refresh
uploads the buffer once, and subsequent refreshes upload changed ranges. A
known GPU writer prevents adoption. Run the `startup_mesh86_material_backing_`
tests for the large raw SRV, 480-byte view and GPU writer controls.
Scalar loads keep the original raw descriptor range, including when a load
extends past its end. Desktop buffer bounds checks provide the zero result.
A raw descriptor with a null address and no records uses a zero view.

A root SRV with a proven read span can take a recording-owned snapshot from
validated XMem mappings when no registered buffer owns the address. With
material refresh enabled, a dynamic root can use the remainder of one combined
XMem mapping, within the snapshot pool limit. A registered placed buffer can
supply the full range from the address to the end of its backing. Other tracked
aliases must be clear of live resource backings. The committed root probe checks
an explicit GPU alias, a stale address-only upload, and a GPU read more than one
page after the start of a dynamic root view.
Validation of an XMem snapshot finishes before reserving upload space. The
same-frame cache can reuse the retained slice for identical source bytes.
A source write creates a separate slice, keeping recorded draws immutable.

The native heap can read a dword through an identity-mapped raw or stride-four
structured SRV. An `R32_UINT` Texture1D supplies the same dwords through a GPU
copy of its selected mip. Explicit buffer and texture records may refer to a
slot in the bound logical heap. The runtime uses the heap's actual descriptor
increment. Dynamically indexed candidates keep dimension-correct null
descriptors until their resources can be staged within the frame budget.

`X2W_D3D12_MESH_STATS=1` samples native direct and indirect Mesh86 dispatches
on adapters that support mesh pipeline statistics. The queue fence orders the
readback of mesh, clipping and pixel invocation counts. Set
`X2W_D3D12_MESH_STATS_KEY` to sample one pipeline key or a comma-separated
list of up to 16 hexadecimal keys.
For native indirect mesh, the same sample reads the three group counts from
the desktop argument buffer immediately before the draw. The log reports
separate counts from the guest CPU mapping when that mapping is readable.

Set `X2W_D3D12_MESH_COLOR_KEY` to one hexadecimal pipeline key or a list of up
to 16 comma-separated keys to compare render target zero immediately before
and after the first eligible native mesh dispatch that matches. The
fenced `x2w-mesh-color` log gives the frame, target, format, dimensions, and
counts of changed texels and changed RGB texels. This samples one eligible
recording per run, with up to 64 MiB of readback for both copies together.
It supports single-sample, single-slice, single-mip RGBA16F and supported
four-channel 8-bit targets. The counts measure changes to that target. The
presented image must be checked separately.
With the RTX 4060 Laptop GPU and WARP, the indexed raw fixture reports eight
RGB changes during a direct dispatch to an RGBA16F target. The independent
pixel readback finds eight green texels with the exact half-float values.

Native Mesh86 material tables can bind fixed Texture3D SRVs. The indexed
raw fixture uses a compute dispatch to write red and green into different
depth slices of R10G10B10A2_UNORM and R11G11B10_FLOAT textures. After the
writer's fence, the indirect mesh dispatch reads the green slice through
the fixed material table and checks all eight pixels. A buffer SRV
substituted at the same slot leaves the target clear.

The native compute runtime specializes full-width fixed image stores when
the bound 2D or 3D UAV is R32_UINT. The variant stores the first source
DWORD as an integer, while the other bound outputs retain their floating
point stores. The cache keys the variant by the shader request and the
typed table locations. The first dispatch with that combination waits
for the variant, and each dispatch validates its current views.

Set `X2W_D3D12_MESH_ARGUMENT_TRACE_KEY` to log up to 4,096 indirect attempts
for the same kind of key list, including offsets for refused calls and native
buffer addresses for recorded calls. Join the recording ID with the queue
submission log and the fenced compute output. This trace allocates no GPU
readbacks. The statistics option still measures the groups the GPU actually ran.

`X2W_D3D12_MESH_EXPORTS=1` adds an opt-in mesh UAV for clip-space positions
and pre- and post-translation triangle indices from the first four groups of
direct dispatches. The same readback samples the geometry stream, transform,
projection and vertex decode inputs. It reports counts and input words in the
runtime log. Set `X2W_DRAW_DUMP_DIR` to an existing local output directory to
save the sampled records for offline inspection.

A local sample on an RTX 4060 Laptop GPU created four desktop mesh PSOs. A
root SRV initially returned unrelated bytes from an older upload. After the
snapshot change, the sampled vertex decode parameters matched the current CPU
memory, and one pipeline repeatedly recorded 585 mesh primitives, two clipping
outputs and 256 pixel invocations. The other sampled pipelines completed with
zero clipping outputs. Visible scene output remains unverified.

With the fixed mesh path refused, a separate local sample recorded native
indirect mesh commands. All 21 completed samples had zero in each of the
three group counts and zero mesh invocations. An initialization compute
program targeting the same copied buffer was refused at its UAV binding.
`X2W_COPIED_OBJECT_UAV_KEY` accepts a full, counterless copied-buffer view
for one compute request key. The fixture checks that the selected program
can record with a full view and still refuses a partial view. The initializer
writes `(0,1,1)` and a separate compute pass must supply the group count. The
scoped run completed 22 readbacks with those values in the desktop resource
and `(0,0,0)` in the CPU mapping.

Translated indirect compute with a single rootless command can bind fixed
texture views through the same checks as a direct dispatch. The texture
fixture uses a GPU-written `(3,2,2)` dispatch record and checks the complete
output against the direct dispatch. A missing view preserves the output.
A buffer can supply both the indirect arguments and a read-only SRV.
The dispatch keeps both read states and refuses an argument buffer used
as an output UAV. The shared-buffer fixture reads the GPU-written group
count through the SRV while using the same record to launch the dispatch.

The C++ compute translator also recognizes a four-word descriptor load whose
heap byte offset comes from a root constant shifted left by five. The runtime
resolves that constant to a fixed raw SRV using the bound heap's logical
descriptor increment and checks the byte range. The RTX 4060 fixture reads
the same 320 reference words through direct and indirect dispatches. An unset
constant or a slot outside the heap leaves the output untouched. The native
part of this fixture reports a capability skip on the local WARP adapter.
For a GPU-backed root-selected SRV, the runtime validates the full descriptor
range against the resource. The 16 MiB limit still applies to title-memory
snapshots. The wide-buffer control reads beyond that offset in a 17 MiB
buffer through an indirect dispatch and compares all 320 output words.
With material refresh enabled, a root-selected input can also use the
existing submit-time refresh for copied placements with no known GPU writer.
The copied variant writes the source words after recording and checks that the
dispatched shader reads the updated copy. Without refresh the copied variant
is refused and its output retains the sentinels.

The culling compute path can gather four depth texels at an explicit mip
with a signed six-bit offset per axis. The offset applies in texels of that
mip. The captured transparent-black border shape keeps its border taps.
The gather fixtures compare the four lanes against the selected mip and
include lower and upper edge controls and non-sequential address (NSA)
operands for the coordinates and level.

`X2W_NATIVE_COMPUTE_RAW_HEAP_KEY` enables a native GPU-selected raw SRV
experiment for one compute request. `X2W_NATIVE_COMPUTE_RAW_HEAP_KEYS`
accepts a comma-separated list of up to 16 hexadecimal keys, so the
initializer, culling and consumers can be compared with paired culling passes
enabled in one run. The mapped variant can prove that a scalar register is
initialized on every path to an instruction when a saved SCC value guards
that use. The hardware fixture changes only the groups that initialize the
register and refuses a control that reverses the guard.
Creating the guest PSO queues translation.
The first matching dispatch waits if the native variant is still compiling.
The runtime projects validated
buffer views from the bound logical heap into a recording-owned descriptor
heap. It also accepts verified linear hardware buffer records with identity
selectors. A deferred GPU-backed buffer view at a dword-aligned byte offset
can use a recording-owned copy at the desktop raw-view alignment. For a
copied placement the fixture enables `X2W_TRANSLATED_INDIRECT_COPY_RANGES=1`
to prove a same-list GPU writer covers the view. Identical copy ranges in
one dispatch share the same slice. A sparse slot map sends
empty, out-of-range and incompatible entries to the null raw SRV. Writable
output resources are excluded.
The runtime checks the extent and placement of copied UAVs. With
`X2W_MESH86_MATERIAL_REFRESH=1`, a counterless compute UAV can write a
DWORD-aligned subrange of an already adopted buffer if its placement is
unique and the runtime has no other known writer for that backing. Later
refreshes upload consecutive changed DWORDs from the title CPU memory.
This preserves GPU results at unchanged CPU addresses even when both sides
of a write range are modified in the same page. The submission waits for
the refresh before running a writer or an indirect consumer of the backing.
Changed runs for one mixed backing share one staging allocation and keep
their individual GPU destinations. If the runtime loses the CPU comparison
baseline after upload or cannot stage the changes, it refuses the refresh
to preserve the GPU data.
The CPU side continues to see title memory. This path preserves data for
desktop GPU consumers of the backing.
The RTX 4060 fixture uses an indirect dispatch and reads the slot number from
a GPU buffer. It checks 320 output words for a view on a later heap page and
tests empty, out-of-range, swizzled and output-alias slots. The hardware record
and exact-offset variants compare the same output words. Another positive case
places the index in a fixed-table SRV and changes it after recording to
check submit-time refresh. A formatted XYZW store in this variant writes
the X component into the scalar `R32_UINT` view. The hardware fixture
checks its output and rejects a four-channel view. The WARP adapter reported
that it lacks 32-lane waves.

`native_compute_pack_hardware` tests raw, typed and structured partial UAV
views on a copied backing. The compute shader writes the view through the
shim. Then the CPU overwrites every third word, with 107 disjoint changes
inside and outside the view. The fixture allows one staging buffer. A copy
on a second submission reads all 320 words back for comparison against
the original GPU output and the CPU updates. The existing
partial-view control with the refresh mode disabled remains a refusal.

```powershell
ctest --preset release --no-tests=error -j 1 -R '^(native_compute_pack_hardware|startup_mesh86_material_backing(_large|_provenance)?_(hardware|warp)|startup_indirect_mesh_(cache|xmem_arguments(_skip_wait)?)_(hardware|warp)|linear_buffer_backing_(default|copy)_(hardware|warp))$'
```

All 17 selected tests passed on the Release worktree based on `e958b8e87`,
on Windows 11 `26300.9974` with WARP and the RTX 4060 Laptop GPU
(`616.56`). The native compute fixture used the D3D12 debug layer.

The GPU-selected compute heap keeps candidates by chunks of 256 logical
slots. A shim-allocated view heap uses Windows write-watch to find which
chunks to read again. For caller-supplied memory, the runtime compares each
chunk with a CPU snapshot and only decodes changed chunks. This path still
compares the full heap. Nonzero chunks keep an extra CPU copy of their bytes,
and all-zero chunks share one zero block. Both paths
resolve the candidate resources for each recording and build a private GPU
heap. Earlier dispatches retain their descriptors until their fences retire.

Mesh passes that index the full texture heap share that same descriptor
snapshot and write-watch cursor. They resolve texture handles and backing
again for each draw. Pixel-only passes with bounded slot ranges keep the
range-limited walk. `X2W_DIAG_RAW_HEAP_SYNC=1` reports the Mesh86 scanned
slots, compared bytes and projection time, and `full` selects the per-slot
walk for comparison. The indexed-raw fixture draws through a 65,536-slot
heap, repeats the draw, then erases the texture token before a third draw.
It reads back both the earlier draw and the result after erasing the token.
On the RTX 4060 Laptop GPU (`32.0.16.1656`, Windows `26300.9974`,
Release worktree based on `e958b8e87`, D3D12 debug layer enabled), the
incremental path decoded 65,536, zero and 256 slots. The full path decoded
65,536 slots each time. Across eight alternating A/B pairs after warmup, the
unchanged second draw's median CPU projection took 620 µs with a full walk
and 124 µs with comparison. Both modes retained all eight earlier pixels and
left the target clear after the rewrite.

The heap-word fixture records 25 indirect dispatches before submitting the
list. It writes a null descriptor and a hardware buffer descriptor directly
into the selected slot, restores the SRV through the device, and changes
an unrelated chunk. It checks every dispatch's output by readback. It
compares the incremental path with a full scan in the same build.
The benchmark reports slot counts, bytes submitted for comparison and
median CPU time inside the mapping and binding function after two warmup
recordings. Set `X2W_TEST_RAW_HEAP_BENCH=1` for a one-million-slot heap
within the desktop descriptor limit.

```powershell
$env:X2W_TEST_RAW_HEAP_BENCH = '1'
ctest --preset dev --no-tests=error -j1 -V -R '^startup_compute_dispatch_heap_word_hardware$'
Remove-Item Env:X2W_TEST_RAW_HEAP_BENCH
```

On the RTX 4060 Laptop GPU (driver `616.56`, Windows `26300.9974`,
Release build based on `e958b8e87` with local changes, D3D12 debug layer
enabled), both million-slot runs passed all dispatch readbacks. Over 23
recordings after warmup, the full path decoded 23,000,000 slots and each
incremental path decoded 832. The shim-allocated heap recorded medians of
5.63 to 0.78 ms and 3.24 to 0.65 ms for full to incremental. The caller-supplied
heap recorded 3.84 to 5.14 ms and 2.84 to 2.73 ms. Its incremental path
compared 32,000,000 bytes of descriptor memory per recording and the
recording time showed no consistent improvement. The fixture measures CPU
recording work for a sparse heap.

A local RTX 4060 sample completed a translated culling dispatch of
`(378,1,1)`. Its GPU readback contained one nonzero Mesh86 command at
record 0 in the 1,024-record output table. A Mesh86 sample for that same
resource and offset read `(0,1,1)`. The scene also encountered exhausted
material snapshot capacity. The readback establishes a producer result and
leaves the handoff to the draw and visible output unverified.

A later local comparison on the RTX 4060 Laptop GPU (`616.56`, Windows
`26300.9974`, base `e958b8e87`) traced the initializer, two culling passes
and an indirect depth draw in one reference command list. With both culling
keys enabled, the stand-in submitted a list with the initializer and both
passes targeting the same argument buffer. Its completed samples contained
only `(0,1,1)` records. An indirect culling input also read back with zero
X groups. The captured reference bound a buffer at compute table 0 byte
offset `0x20` (the reference log's `Srv s0+8`), while the stand-in's first
sampled culling pair read zeros from a null descriptor at that offset.
The next sampled list was recorded,
then a Present fence wait exceeded two seconds and the process stopped
before that list's submission was observed. With the extra compute
readbacks disabled, the mesh pass completed 44 samples of its arguments
and pipeline statistics. All 44 recorded zero X groups and zero mesh
invocations. This run reached the same access violation later. A nonzero
scene handoff remains unverified.
The runtime maps a console single-pass dispatch signature (`0x69`) with one
12-byte argument, no root signature and zero flags to the desktop Dispatch
signature. The source-built indirect fixture uses the same GPU-written group
record for both signatures. A console signature with another stride keeps
the placeholder refusal.
The source-built indirect mesh fixture separately checks that
the renderer consumes fresh GPU-written arguments and a root SRV after the
producer waits, and that it refuses a recorded but unsubmitted writer.

The cache fixture records a source-built initializer, two indirect compute
passes separated by UAV barriers, and an indirect Mesh86 draw on the same
command list. On WARP and the RTX 4060, a visible candidate writes
`(1,1,1)` and changes four of eight checked pixels in each of three color
targets. An occluded candidate and either missing pass leave `(0,1,1)` and
all three targets clear. The argument guards remain intact.

With `X2W_MESH86_MATERIAL_REFRESH=1`, fixed, root and GPU-selected compute
SRVs can register pages of a verified copied placement for submit-time
refresh. The GPU-selected heap checks the view's resource, range, format
and output aliases before registration. A dword-aligned raw interval that
starts between desktop SRV alignment boundaries uses a view beginning at
the previous 16-byte boundary. The slot map records the byte bias, which
the shader adds without exposing the aligned prefix. The original upper
bound remains the SRV's exclusive end. This follows the local reference's
raw root-view addressing and eliminates a GPU copy for each unaligned slot.
The regression reads the same output with four additional unselected views
totalling over 40 MiB. The raw-heap fixture also writes the input after
recording and verifies all 320 words on the RTX 4060. The copied-buffer
case refreshes 4,096 bytes of a 24,576-byte placement. With refresh disabled
the same slot reads zero.

Repeated address-only SRVs with the same owner, guest address and view
length share a successful range check within one heap projection. Logical
slots still keep their own map entries. Each new dispatch resolves the owner
again, and submission checks the selected ranges for ownership and alias
changes before copying. The heap-word fixture publishes the same view in
255 slots plus a narrower overlapping view and an unreadable control. It
reads through the last repeated slot, checks both submissions against the
current CPU contents, and reports fresh range checks and reused windows via
`X2W_DIAG_RAW_HEAP_SYNC=1`.
On the RTX 4060 Laptop GPU (`32.0.16.1656`, Windows `26300.9974`,
Release worktree based on `e958b8e87`, D3D12 debug layer enabled), the same
fixture reduced range checks from 257 to 3. Over eight alternating A/B
pairs after warmup, the median resource-resolution time fell from 9.78 ms
to 8.87 ms. All 320 words matched on each of the two submissions in both
variants. These timings cover the fixture's repeated views.

The same mode registers copied compute UAVs from root descriptors, explicit
view tokens and hardware descriptors. An adopted writable backing compares
CPU changes at DWORD granularity so later refreshes keep unchanged GPU data.
Fixtures verify a whole view, partial and typed views, a root UAV, and a
hardware descriptor. A second submission checks that GPU writes survive
sparse CPU updates. Root SRVs and UAVs also work with the single-command
translated indirect dispatch that has no command-signature root arguments.

The fixtures cover desktop bindings and GPU handoff. A nonzero culling
result with the scene's inputs remains unverified.

`X2W_COMPUTE_SNAPSHOT_KEY` selects up to four recorded indirect dispatches
of one translated program. With `X2W_DRAW_DUMP_DIR` set to an existing
directory, the fence-completed captures contain the arguments, fixed buffer
inputs, and buffer UAV contents before and after the dispatch. Each copied
range is limited to 8 MiB. `X2W_COMPUTE_SNAPSHOT_FULL_INPUT=1` raises that
limit to 192 MiB on captures one and three for input views sharing the
indirect argument's backing. Longer views are reported as prefixes.

The heap map records the table passed to the shader. Its companion `views`
file records six little-endian 64-bit values per inspected buffer slot in
order. These are the logical slot, result, packed entry, backing GPU VA,
view offset and view length. Result zero denotes a mapped view. Results one
through four denote a missing view, an unsupported extent or alignment, an
output alias and an unavailable refresh respectively. Use the GPU capture
log to associate these rows with a submitted command. The `unresolved`
file carries six little-endian 32-bit words for each result-one row. It
records the logical slot, per-capture reason ID and four original descriptor
words. The log gives the text for each reason ID. The source-built raw
heap fixture compares the captured arguments, selected map entry and UAV
bytes with its independent control results.

With `X2W_MESH86_MATERIAL_REFRESH=1`, the dynamic RAW heap also binds
validated slot 70 address-backed SRVs. One read-only DEFAULT buffer
serves each address backing already published by slot 70. The recording
keeps its views and retains the buffer. At submission the refresh code
merges ranges from the closed lists, checks live XMem aliases for overlaps,
and copies changed pages from the guest mapping. The copy queue waits for
earlier consumers before overwriting the mirror, and new consumers wait
for the refresh. The same closed list can therefore use current data on
a later submission without republishing its SRVs. The original slot 70
backing still serves ordinary native bindings.

The mapped RAW heap fixture writes a decoy to the address-backed source
before recording, replaces it before the first submission, and modifies
one word before replaying the closed list. It checks every output word on
both submissions. With refresh disabled, this case maps to the null view.

For two slot 70 views of the same title bytes, a private mirror that already
covers the narrower interval can serve both descriptors. The mapped RAW heap
fixture publishes distinct native resources for a 1280-byte view and a
1272-byte view starting four bytes later. The translated heap snapshot
requires them to share one GPU buffer with the narrower view rebased by four
bytes. Before reuse, that check reported different GPU buffer addresses.

For a title-backed buffer, recording a copy no longer makes the desktop
backing GPU-authored. The queue refreshes title data before executing the
batch, and records copy provenance after submitting its lists. The
`startup_mesh86_material_backing_pending_copy` fixture closes a writer
list without submitting it and then reads both title words on the GPU.
The previous build refused the read. The separate provenance fixture
submits the copy and verifies that the later material bind still refuses
to overwrite the GPU-authored backing.

For a material backing already adopted when a copy is submitted, the
runtime keeps the submitted destination intervals and refreshes the CPU
spans between them. It uses the queue's producer fences even when the
CPU spans are unchanged. The partial-copy fixture overwrites two middle
bytes of a DWORD on the GPU, changes the CPU values on both sides, and
checks the merged bytes in a later GPU read. A repeated read with unchanged
CPU values performs no additional refresh.

Mesh address snapshots may now reuse an immutable slice in a later frame.
The lookup checks the address and exact content, then verifies the upload
chunk generation and holds it with the new recording. The snapshot pool
and CPU cache retain their 128 MiB and 32 MiB limits.

```powershell
ctest --test-dir out/build/mesh86-main-0dd65da11 --no-tests=error -j 1 --output-on-failure -R '^(native_compute_pack_hardware|startup_compute_(dispatch_heap_word|root_srv_dispatch)_(warp|hardware)|startup_slot67_indirect_dispatch_(warp|hardware)|startup_compute_root_uav_native_hardware|startup_(mesh86_material_backing(_large|_provenance)?|indirect_mesh_cache|upload_pressure)_(warp|hardware)|linear_buffer_backing_(default|copy)_(warp|hardware))$'
```

The 22 selected tests passed on the Release worktree based on `e958b8e87`
on Windows 11 `26300.9974`, WARP and the RTX 4060 Laptop GPU (`616.56`).
The native shader fixtures ran with the D3D12 debug layer. Separately,
`startup_compute_root_uav_native_warp` reported a failure on both the
pre-change runtime and the new build. This WARP adapter reports at most
four lanes, while the published fixture shader requests 32. The rejection
emits D3D12 message 622 before the fixture can report a capability skip.

### Copied compute UAV writeback

`X2W_COPIED_UAV_WRITEBACK=1` enables writeback for the copied compute UAVs
accepted with `X2W_MESH86_MATERIAL_REFRESH=1`. The queue coalesces declared
output ranges and records GPU snapshots immediately before and after the
submitted lists. A completion worker applies changed DWORDs to still-live
title memory before the wrapper publishes a completed guest fence. The
merge keeps a CPU store that changed the word after submission. It updates
the CPU refresh baseline for each published GPU word. The shim captures
XMem page identities before refreshing upload data and verifies them under
the mapping lock before writing back. Use a matching build of both shims.

The readback pool reuses buffers after their fences and has a 128 MiB
total capacity. Each byte of declared output consumes two bytes in that
pool. An unavailable readback is logged and the GPU submission proceeds.

The RTX 4060 fixture gates the GPU, overwrites one DWORD on the CPU after
submission, and verifies both the GPU results and the retained CPU value
when the guest fence completes. Replaying the same closed list uploads
only that four-byte CPU change and publishes the second GPU write. The
direct and indirect controls both passed with the D3D12 debug layer enabled.
The in-flight XMem control remaps the destination while the GPU is gated.
The replacement page keeps its original bytes and the GPU buffer contains
the expected output.

```powershell
ctest --test-dir out/build/mesh86-main-0dd65da11 --no-tests=error -j 1 --output-on-failure -R '^(startup_compute_root_uav_native_hardware|xmem_section_lease(_single_page|_warp|_hardware))$'
```

```powershell
ctest --preset dev --no-tests=error -j1 -R '^(startup_compute_dispatch_heap(_word)?_(warp|hardware)|native_gather_lod_(controls|(cs|ps)_(warp|hardware))|startup_indirect_mesh_(cache_(warp|hardware)|lease_hardware_dual-trace))$' --output-on-failure
```

A local runtime sample created and selected four desktop Mesh PSOs and
observed their direct dispatch calls. At the time of that sample, all scene
dispatches stopped at resource binding. One needed a 128-byte root SRV with no
mapped backing. The other three needed a large placed buffer view whose desktop
backing did not
alias the guest memory or have a verified GPU producer. Visible scene output
remains unverified.

## Material placed-buffer backing

A native Mesh86 material SRV on a placed buffer whose desktop backing does not
alias title memory no longer stops the bind. The material path adopts the
existing committed desktop resource through the linear-buffer refresh path
(`linear_buffer_backing.h`): the first submission before a consumer copies the
title range, later submissions compare 4 KiB blocks and copy contiguous changed
runs (runs separated by at most one block are merged; more than 1024 runs fall
back to one span). The consumer queue waits for the refresh fence, and a refresh
waits for earlier tracked submissions. The placed backing is reused, so adoption
adds no default-heap VRAM. A submitted copy or bound UAV makes the
desktop bytes authoritative and stops the refreshes.

The source-built fixture places a 64 KiB buffer at an unaligned title address,
so slot 133 keeps a committed default backing. Two raw SRVs at offsets 0 and
`0x8000` are read by one compute dispatch; the readback distinguishes the two
values. Changing one title word changes only that SRV's value, and the refresh
copies four bytes; two disjoint changed words copy two four-byte runs. Sentinels
outside the placed range stay unchanged. The controls refuse an out-of-range
record, a record over the raw-SRV limit, a UAV view token and a released
resource. The fixture reports one adopted backing and no linear placement.

```powershell
ctest --preset release --no-tests=error -R '^startup_mesh86_material_backing_(warp|hardware)$' --output-on-failure
ctest --preset release --no-tests=error -R '^startup_mesh86_material_backing_mutant_(warp|hardware)$' --output-on-failure
ctest --preset release --no-tests=error -R '^startup_mesh86_material_backing_provenance_(warp|hardware)$' --output-on-failure
```

The mutant keeps the bytes visible at adoption; both normal tests must pass and
both mutant tests must fail (the CTest entries use `WILL_FAIL`).

A GPU write submitted before the first material bind is remembered by
`note_gpu_write` even when linear-buffer tracking is off; adoption then fails
closed with the named refusal instead of refreshing the GPU bytes from stale
title memory. The provenance control seeds a GPU copy while tracking is off,
resolves the first material view (refused) and verifies the GPU bytes survive.
A write performed outside the shim, for example through a desktop list that
bypasses the copy slots, is still not visible. The changed-run comparison runs at each submit
over the whole resource and the first refresh copies it whole, so a 174 MiB
resource still costs a 174 MiB compare per submission even when few bytes
changed. The fixture measures refresh bytes and the reused backing; it does not
measure frame time or peak VRAM against the DXGI budget on a title scene.
+
## Presented-frame proof (#3641)

`tests/startup_mesh86_present_check.py` publishes the constants-only pair of
`tests/startup_indirect_mesh.hlsl`, then records one slot 86 DispatchMesh with
groups (1,1,1) into a 4x2 RGBA8 target with three attachments. It reads the
target back before composition, composites the target as plane 0 with the
window's selection (`composite_steps`) and compositor (`PlaneCompositor`), and
reads the presented plane back. The same frame without its ExecuteIndirect
call must leave both frames at the clear colour.

The fixture also records the sampled draw's root SRV shape (a 128-byte window
with no mapped backing). The published constants-only profile refuses that
root before any record or submission, so the first refusal is reported apart
from the colour evidence. The target and presented readbacks live in the
fixture; the runtime adds no readback, allocation or CPU wait to the normal
rendering path.

`X2W_MESH86_PRESENT_TRACE=1` (also `X2W_D3D12_TRACE_DIRECT_MESH=1`) adds at
most 48 rows per stage and prints the record, close and submit stages of one
recording:

```text
x2w-mesh86-present record list=... recording=... guest_pso=... pso=... mesh86=... groups=1,1,1 groups_known=1 root=... targets=3 format=28
```

The close and submit rows repeat the list pointer and recording ID. The record
row reads the group counts from the title's argument record. Without the
switch the runtime takes one cached environment check per recorded mesh draw
and prints nothing.

```powershell
ctest --preset release --no-tests=error -j1 -R '^startup_mesh86_present_(warp|hardware)$' --output-on-failure
```
