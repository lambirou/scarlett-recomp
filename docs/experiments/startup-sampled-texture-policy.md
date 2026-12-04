# Startup sampled textures and upload memory pressure

`X2W_D3D12_SAMPLED_TEXTURE_BUDGET=1` lets a supported slot 133 SRV in a title descriptor heap carry its view record until a translated command needs the texture. This works with both inline and device-vtable descriptor calls. A copy between title heaps keeps the logical record. Creating or copying an SRV in a desktop-only heap materializes the backing and writes a desktop descriptor. An explicit translated texture input requires the backing's current contents. If allocation or staging fails, the command returns a binding refusal. Mesh86's optional heap staging also accounts for local and shared DXGI use, system commit and room for incoming writable targets and shadow buffers.

Eligible non-writable slot 133 textures use non-overlapping pieces of 64 MiB default heaps. The heap stays alive through the final resource reference, including references held for recorded and submitted commands. Empty heaps may then be released. Set `X2W_D3D12_RELEASE_RETIRED=1` to release eligible wrappers' desktop resources after the title's final Release and the relevant queue fences. The `x2w-budget sampled slots` line records logical SRV writes, pool blocks and capacity, allocated span and live shadow bytes.

`X2W_D3D12_TRIM_UPLOAD_RINGS=1` trims completed upload and snapshot chunks under physical memory or commit pressure. It keeps bytes available to a closed list that can still be resubmitted and to any open recording or pending queue. When it releases a chunk, the generation changes before the slot can be allocated again. The `x2w-render upload pressure reclaimed` line records each pool's committed bytes before and after a trim. The C++ checks inject pressure and fence states independently of the machine's current budget.

```powershell
cmake --build --preset dev --target startup_resource_retire_title startup_texture_staging_budget upload_reservation_check
ctest --preset dev -j 1 --no-tests=error --output-on-failure -R '^(startup_sampled_texture_policy_(vtable_)?(warp|hardware)|startup_texture_staging_budget|upload_reservation|startup_snapshot_pool_totals)$'
```
