#pragma once

#include <d3d12.h>
#include <algorithm>
#include <limits>
#include <new>
#include <utility>
#include <vector>

namespace x2w_startup::stencil_plane_writeback {

inline constexpr UINT stencil_subresource = 1;

struct Footprint {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
    UINT64 bytes = 0;
    UINT twin_subresource = 0;
};

inline UINT plane_span(const D3D12_RESOURCE_DESC& depth)
{
    return UINT{depth.MipLevels} * depth.DepthOrArraySize;
}

inline bool supports(const D3D12_RESOURCE_DESC& twin, const D3D12_RESOURCE_DESC& depth)
{
    const auto surface = [](const D3D12_RESOURCE_DESC& desc) {
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0;
    };
    return surface(twin) && surface(depth) &&
        twin.Format == DXGI_FORMAT_R8_TYPELESS && (twin.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
        (depth.Format == DXGI_FORMAT_R24G8_TYPELESS || depth.Format == DXGI_FORMAT_D24_UNORM_S8_UINT) &&
        (depth.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        depth.Width && depth.Height && twin.Width == depth.Width && twin.Height == depth.Height &&
        depth.MipLevels && depth.MipLevels <= D3D12_REQ_MIP_LEVELS && twin.MipLevels == depth.MipLevels &&
        depth.DepthOrArraySize && depth.DepthOrArraySize <= D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION &&
        twin.DepthOrArraySize == depth.DepthOrArraySize &&
        depth.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && depth.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}

inline bool fits_stencil(const Footprint& copy, const D3D12_RESOURCE_DESC& depth)
{
    if (!depth.MipLevels || depth.MipLevels > D3D12_REQ_MIP_LEVELS ||
        copy.twin_subresource >= plane_span(depth)) return false;
    const auto mip = copy.twin_subresource % depth.MipLevels;
    const auto width = (std::max)(UINT64{1}, depth.Width >> mip);
    const auto height = (std::max)(1u, depth.Height >> mip);
    const auto& f = copy.placed.Footprint;
    const bool r8 = f.Format == DXGI_FORMAT_R8_TYPELESS || f.Format == DXGI_FORMAT_R8_UNORM ||
        f.Format == DXGI_FORMAT_R8_UINT || f.Format == DXGI_FORMAT_R8_SNORM || f.Format == DXGI_FORMAT_R8_SINT;
    return r8 && copy.placed.Offset == 0 && depth.Width && depth.Height && f.Width == width && f.Height == height &&
        f.Depth == 1 && f.RowPitch >= f.Width && f.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0 &&
        copy.bytes != (std::numeric_limits<UINT64>::max)() &&
        copy.bytes >= UINT64{f.RowPitch} * (f.Height - 1) + f.Width;
}

// The twin uses a single plane. Stencil follows all the depth subresources
// in mip-then-array order. Scratch starts at offset zero for every copy.
inline bool query_footprint(ID3D12Device* device, const D3D12_RESOURCE_DESC& twin,
                            const D3D12_RESOURCE_DESC& depth, UINT twin_subresource, Footprint& out)
{
    out = {};
    if (!device || !supports(twin, depth) || twin_subresource >= plane_span(depth)) return false;
    Footprint copy;
    copy.twin_subresource = twin_subresource;
    UINT rows = 0;
    UINT64 row_bytes = 0;
    device->GetCopyableFootprints(&depth, plane_span(depth) + twin_subresource, 1, 0,
                                  &copy.placed, &rows, &row_bytes, &copy.bytes);
    if (rows != copy.placed.Footprint.Height || row_bytes != copy.placed.Footprint.Width || !fits_stencil(copy, depth))
        return false;
    out = copy;
    return true;
}

inline bool query_footprint(ID3D12Device* device, const D3D12_RESOURCE_DESC& twin,
                            const D3D12_RESOURCE_DESC& depth, Footprint& out)
{
    out = {};
    if (plane_span(depth) != 1) return false;
    return query_footprint(device, twin, depth, 0, out);
}

struct Footprints {
    std::vector<Footprint> subresources;
    UINT64 scratch_bytes = 0;
};

inline bool query_footprints(ID3D12Device* device, const D3D12_RESOURCE_DESC& twin,
                             const D3D12_RESOURCE_DESC& depth, Footprints& out)
{
    out = {};
    if (!device || !supports(twin, depth)) return false;
    try {
        Footprints copies;
        copies.subresources.resize(plane_span(depth));
        for (UINT index = 0; index < copies.subresources.size(); ++index) {
            auto& copy = copies.subresources[index];
            if (!query_footprint(device, twin, depth, index, copy)) return false;
            copies.scratch_bytes = (std::max)(copies.scratch_bytes, copy.bytes);
        }
        out = std::move(copies);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

struct CopyPlan {
    D3D12_TEXTURE_COPY_LOCATION source{}, staging{}, target{};

    // An open list with the twin in COPY_SOURCE and the buffer in COPY_DEST.
    void record_to_buffer(ID3D12GraphicsCommandList* list) const
    {
        list->CopyTextureRegion(&staging, 0, 0, 0, &source, nullptr);
    }

    // Transition the buffer to COPY_SOURCE and the stencil subresource to COPY_DEST first.
    void record_to_stencil(ID3D12GraphicsCommandList* list) const
    {
        list->CopyTextureRegion(&target, 0, 0, 0, &staging, nullptr);
    }

    // The stencil subresource is in COPY_SOURCE and the buffer in COPY_DEST.
    void record_from_stencil(ID3D12GraphicsCommandList* list) const
    {
        list->CopyTextureRegion(&staging, 0, 0, 0, &target, nullptr);
    }

    // Transition the buffer to COPY_SOURCE and the twin subresource to COPY_DEST first.
    void record_to_twin(ID3D12GraphicsCommandList* list) const
    {
        list->CopyTextureRegion(&source, 0, 0, 0, &staging, nullptr);
    }
};

// The caller retains all three resources through execution and owns the barriers.
inline bool prepare(ID3D12Resource* twin, ID3D12Resource* through, ID3D12Resource* depth,
                    const Footprint& footprint, CopyPlan& out)
{
    out = {};
    if (!twin || !through || !depth) return false;
    const auto target = depth->GetDesc();
    const auto buffer = through->GetDesc();
    if (!supports(twin->GetDesc(), target) || !fits_stencil(footprint, target) ||
        buffer.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || buffer.Width < footprint.bytes)
        return false;
    out.source = {twin, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    out.source.SubresourceIndex = footprint.twin_subresource;
    out.staging = {through, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    out.staging.PlacedFootprint = footprint.placed;
    out.target = {depth, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    out.target.SubresourceIndex = plane_span(target) + footprint.twin_subresource;
    return true;
}

} // namespace x2w_startup::stencil_plane_writeback
