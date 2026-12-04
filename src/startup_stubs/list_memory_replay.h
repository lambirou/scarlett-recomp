#pragma once

#include <array>
#include <d3d12.h>
#include <wrl/client.h>

namespace x2w_startup {

struct ListMemoryGraphicsState {
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> target_heap, depth_heap;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
    D3D12_CPU_DESCRIPTOR_HANDLE depth{};
    bool attachments_saved = false;
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
    UINT viewport_count = 0, scissor_count = 0;
    std::array<float, 4> blend_factor{};
    bool blend_factor_set = false;
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 32> root_srvs{};

    // OMSetRenderTargets consumes CPU descriptors when recorded. Keep the
    // actual views it saw even when the title rewrites their original slots.
    void save_attachments(ID3D12Device* device, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets,
                          const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil)
    {
        attachments_saved = false;
        depth = {};
        if (count && !target_heap) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, static_cast<UINT>(targets.size())};
            if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&target_heap)))) return;
        }
        if (depth_stencil && !depth_heap) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
            if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&depth_heap)))) return;
        }
        if (count) {
            const auto base = target_heap->GetCPUDescriptorHandleForHeapStart();
            const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            for (UINT i = 0; i < count; ++i) {
                targets[i] = {base.ptr + SIZE_T{i} * step};
                device->CopyDescriptorsSimple(1, targets[i], render_targets[i], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            }
        }
        if (depth_stencil) {
            depth = depth_heap->GetCPUDescriptorHandleForHeapStart();
            device->CopyDescriptorsSimple(1, depth, *depth_stencil, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        }
        attachments_saved = true;
    }
};

} // namespace x2w_startup
