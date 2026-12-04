#pragma once

#include "startup_stubs/resource_budget.h"
#include "startup_stubs/sampled_texture_policy.h"

#include <d3d12.h>
#include <wrl/client.h>
#include <memory>
#include <mutex>
#include <vector>

namespace x2w_startup {

// No two resources ever occupy overlapping ranges of a block. Reclaiming an
// empty block leaves its physical reuse to D3D12 and needs no alias barrier.
class SampledTexturePool {
    struct Block {
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        SampledTextureBlockSpace space;
    };

    class Placement final : public IUnknown {
    public:
        explicit Placement(std::shared_ptr<Block> value) : block(std::move(value)) {}

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
        {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }

        ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG count = InterlockedDecrement(&refs);
            if (!count) delete this;
            return count;
        }

    private:
        LONG refs = 1;
        std::shared_ptr<Block> block;
    };

public:
    struct Snapshot { UINT64 blocks = 0, capacity = 0, allocated = 0; };

    static bool compatible(const D3D12_RESOURCE_DESC& desc)
    {
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1 &&
            desc.Flags == D3D12_RESOURCE_FLAG_NONE && desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }

    UINT64 growth(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT64 backing)
    {
        if (!compatible(desc) || backing > SampledTextureBlockSpace::capacity / 2) return backing;
        const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc);
        std::lock_guard lock(mutex);
        for (const auto& block : blocks) {
            if (block->device.Get() == device &&
                block->space.next(allocation.SizeInBytes, allocation.Alignment) != SampledTextureBlockSpace::unavailable)
                return 0;
        }
        return SampledTextureBlockSpace::capacity;
    }

    HRESULT create(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, ID3D12Resource** out,
                   UINT64 growth_limit = UINT64_MAX) try
    {
        if (!compatible(desc)) return S_FALSE;
        const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc);
        if (!allocation.SizeInBytes || allocation.SizeInBytes > SampledTextureBlockSpace::capacity / 2 ||
            SampledTextureBlockSpace{}.next(allocation.SizeInBytes, allocation.Alignment) == SampledTextureBlockSpace::unavailable)
            return S_FALSE;

        std::lock_guard lock(mutex);
        std::shared_ptr<Block> block;
        UINT64 offset = 0;
        for (const auto& candidate : blocks) {
            if (candidate->device.Get() != device) continue;
            const auto at = candidate->space.next(allocation.SizeInBytes, allocation.Alignment);
            if (at != SampledTextureBlockSpace::unavailable) {
                block = candidate;
                offset = at;
                break;
            }
        }
        const bool grow = !block;
        if (grow) {
            if (growth_limit < SampledTextureBlockSpace::capacity) return E_PENDING;
            block = std::make_shared<Block>();
            D3D12_HEAP_DESC heap{};
            heap.SizeInBytes = SampledTextureBlockSpace::capacity;
            heap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            heap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
            if (FAILED(device->CreateHeap(&heap, IID_PPV_ARGS(&block->heap)))) return S_FALSE;
            block->device = device;
            x2w_budget::backing_heap(block->heap.Get());
            blocks.reserve(blocks.size() + 1);
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        if (FAILED(device->CreatePlacedResource(block->heap.Get(), offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                nullptr, IID_PPV_ARGS(&resource))))
            return S_FALSE;
        static constexpr GUID key{0x8e908280, 0x0462, 0x4086, {0x98, 0x38, 0x19, 0x44, 0x2d, 0x17, 0xa1, 0xc2}};
        auto* placement = new (std::nothrow) Placement(block);
        if (!placement) return S_FALSE;
        const auto attached = resource->SetPrivateDataInterface(key, placement);
        placement->Release();
        if (FAILED(attached)) return S_FALSE;

        block->space.placed(offset, allocation.SizeInBytes);
        if (grow) blocks.push_back(std::move(block));
        *out = resource.Detach();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return S_FALSE;
    }

    void reclaim()
    {
        std::lock_guard lock(mutex);
        blocks.erase(std::remove_if(blocks.begin(), blocks.end(), [](const auto& block) {
            return block.use_count() == 1 && block->space.cursor != 0;
        }), blocks.end());
    }

    Snapshot snapshot()
    {
        std::lock_guard lock(mutex);
        Snapshot result;
        result.blocks = blocks.size();
        result.capacity = result.blocks * SampledTextureBlockSpace::capacity;
        for (const auto& block : blocks) result.allocated += block->space.cursor;
        return result;
    }

private:
    std::mutex mutex;
    std::vector<std::shared_ptr<Block>> blocks;
};

}  // namespace x2w_startup
