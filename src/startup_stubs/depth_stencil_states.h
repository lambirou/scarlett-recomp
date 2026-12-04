#pragma once

#include <array>
#include <d3d12.h>

namespace x2w_startup::depth_stencil_states {

inline constexpr UINT depth = 1, stencil = 2;

inline bool has_stencil(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_D24_UNORM_S8_UINT || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           format == DXGI_FORMAT_R24G8_TYPELESS || format == DXGI_FORMAT_R32G8X24_TYPELESS;
}

inline UINT writable(DXGI_FORMAT format, UINT flags)
{
    return ((flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) ? 0 : depth) |
           (has_stencil(format) && !(flags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) ? stencil : 0);
}

template<class T>
UINT writes(const T& state)
{
    return (state.DepthEnable && state.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO ? depth : 0) |
           (state.StencilEnable && state.StencilWriteMask ? stencil : 0);
}

inline UINT sampled_plane(DXGI_FORMAT format)
{
    if (format == DXGI_FORMAT_UNKNOWN) return depth | stencil;
    return format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT
        ? stencil : depth;
}

struct States {
    D3D12_RESOURCE_STATES depth = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES stencil = D3D12_RESOURCE_STATE_COMMON;
};

inline D3D12_RESOURCE_STATES attachment_state(UINT mask, UINT plane)
{
    return (mask & plane) ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_DEPTH_READ;
}

// Depth subresources precede the stencil subresources for every mip/array layer.
inline void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, UINT plane_size,
                       States before, States after)
{
    std::array<D3D12_RESOURCE_BARRIER, 16> barriers{};
    UINT used = 0;
    const auto add_plane = [&](UINT first, D3D12_RESOURCE_STATES old_state, D3D12_RESOURCE_STATES new_state) {
        if (old_state == new_state) return;
        for (UINT i = 0; i < plane_size; ++i) {
            auto& barrier = barriers[used++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {resource, first + i, old_state, new_state};
            if (used == barriers.size()) {
                list->ResourceBarrier(used, barriers.data());
                used = 0;
            }
        }
    };
    add_plane(0, before.depth, after.depth);
    add_plane(plane_size, before.stencil, after.stencil);
    if (used) list->ResourceBarrier(used, barriers.data());
}

} // namespace x2w_startup::depth_stencil_states
