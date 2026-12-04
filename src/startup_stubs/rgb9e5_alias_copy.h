#pragma once

#include <d3d12.h>
#include <algorithm>
#include <limits>

namespace x2w_startup::rgb9e5_alias_copy {

struct Footprint {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT from{}, to{};
    UINT64 bytes = 0;
    UINT subresource = 0;
};

// One active copy buffer for this recording. Allocate must hold each returned
// buffer for the recording's lifetime, including buffers replaced by growth.
struct RecordingRows {
    template<class Allocate>
    ID3D12Resource* acquire(UINT64 bytes, Allocate allocate)
    {
        if (!bytes) return nullptr;
        if (bytes <= capacity) return resource;
        auto* next = allocate(bytes);
        if (!next) return nullptr;
        resource = next;
        capacity = bytes;
        return resource;
    }

private:
    ID3D12Resource* resource = nullptr;
    UINT64 capacity = 0;
};

inline bool texture_shape(const D3D12_RESOURCE_DESC& desc)
{
    if (!desc.Width || !desc.Height || !desc.DepthOrArraySize || !desc.MipLevels ||
        desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality != 0) return false;
    UINT64 extent = (std::max)(desc.Width, UINT64{desc.Height});
    switch (desc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (desc.Height != 1 || desc.Width > D3D12_REQ_TEXTURE1D_U_DIMENSION ||
            desc.DepthOrArraySize > D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION) return false;
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (extent > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            desc.DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) return false;
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        extent = (std::max)(extent, UINT64{desc.DepthOrArraySize});
        if (extent > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION) return false;
        break;
    default:
        return false;
    }
    return desc.MipLevels <= D3D12_REQ_MIP_LEVELS && (extent >> (desc.MipLevels - 1)) != 0;
}

inline bool supports(const D3D12_RESOURCE_DESC& source, const D3D12_RESOURCE_DESC& target)
{
    return source.Dimension == target.Dimension && source.Width == target.Width && source.Height == target.Height &&
        source.DepthOrArraySize == target.DepthOrArraySize && source.MipLevels == target.MipLevels &&
        source.Format == DXGI_FORMAT_R32_UINT && target.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        source.SampleDesc.Count == target.SampleDesc.Count && source.SampleDesc.Quality == target.SampleDesc.Quality &&
        texture_shape(source);
}

inline UINT subresource_count(const D3D12_RESOURCE_DESC& desc)
{
    return desc.MipLevels * (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize);
}

inline UINT extent_at_mip(UINT extent, UINT mip)
{
    return (std::max)(1u, extent >> mip);
}

inline bool compatible(const Footprint& copy, const D3D12_RESOURCE_DESC& source, const D3D12_RESOURCE_DESC& target)
{
    if (!supports(source, target) || copy.subresource >= subresource_count(source)) return false;
    const UINT mip = copy.subresource % source.MipLevels;
    const UINT width = extent_at_mip(static_cast<UINT>(source.Width), mip);
    const UINT height = extent_at_mip(source.Height, mip);
    const UINT depth = source.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
        ? extent_at_mip(source.DepthOrArraySize, mip) : 1;
    const auto& from = copy.from.Footprint;
    const auto& to = copy.to.Footprint;
    const UINT64 row_bytes = UINT64{width} * sizeof(UINT);
    return copy.from.Offset == 0 && copy.to.Offset == 0 &&
        from.Format == source.Format && to.Format == target.Format &&
        from.Width == width && to.Width == width && from.Height == height && to.Height == height &&
        from.Depth == depth && to.Depth == depth && from.RowPitch == to.RowPitch &&
        from.RowPitch >= row_bytes && from.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0 &&
        copy.bytes != (std::numeric_limits<UINT64>::max)() &&
        copy.bytes >= UINT64{from.RowPitch} * (UINT64{height} * depth - 1) + row_bytes;
}

// Each copy names the buffer footprint in the format of its own texture.
// The layouts must describe the same bytes before either copy can be recorded.
inline bool query_footprint(ID3D12Device* device, const D3D12_RESOURCE_DESC& source,
                            const D3D12_RESOURCE_DESC& target, Footprint& out, UINT subresource = 0)
{
    out = {};
    if (!device || !supports(source, target) || subresource >= subresource_count(source)) return false;
    Footprint copy;
    copy.subresource = subresource;
    UINT from_rows = 0, to_rows = 0;
    UINT64 from_row_bytes = 0, to_row_bytes = 0, to_bytes = 0;
    device->GetCopyableFootprints(&source, subresource, 1, 0, &copy.from, &from_rows, &from_row_bytes, &copy.bytes);
    device->GetCopyableFootprints(&target, subresource, 1, 0, &copy.to, &to_rows, &to_row_bytes, &to_bytes);
    if (from_rows != copy.from.Footprint.Height || to_rows != from_rows ||
        from_row_bytes != UINT64{copy.from.Footprint.Width} * sizeof(UINT) ||
        to_row_bytes != from_row_bytes || to_bytes != copy.bytes || !compatible(copy, source, target)) return false;
    out = copy;
    return true;
}

struct CopyPlan {
    D3D12_TEXTURE_COPY_LOCATION source{}, buffer_dest{}, buffer_source{}, target{};

    // Source in COPY_SOURCE and buffer in COPY_DEST.
    void record_to_buffer(ID3D12GraphicsCommandList* list) const
    {
        list->CopyTextureRegion(&buffer_dest, 0, 0, 0, &source, nullptr);
    }

    // Buffer in COPY_SOURCE and target in COPY_DEST.
    void record_to_texture(ID3D12GraphicsCommandList* list) const
    {
        list->CopyTextureRegion(&target, 0, 0, 0, &buffer_source, nullptr);
    }
};

// The caller establishes that these are the intended alias pair, tracks their
// states, and retains the three resources until all copies have executed.
inline bool prepare(ID3D12Resource* source, ID3D12Resource* through, ID3D12Resource* target,
                    const Footprint& footprint, CopyPlan& out)
{
    out = {};
    if (!source || !through || !target || !compatible(footprint, source->GetDesc(), target->GetDesc()))
        return false;
    const auto buffer = through->GetDesc();
    if (buffer.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || buffer.Width < footprint.bytes) return false;
    out.source = {source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    out.source.SubresourceIndex = footprint.subresource;
    out.buffer_dest = {through, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    out.buffer_dest.PlacedFootprint = footprint.from;
    out.buffer_source = {through, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    out.buffer_source.PlacedFootprint = footprint.to;
    out.target = {target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    out.target.SubresourceIndex = footprint.subresource;
    return true;
}

} // namespace x2w_startup::rgb9e5_alias_copy
