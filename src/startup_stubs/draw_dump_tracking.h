#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "startup_stubs/d3d12_teardown.h"
#include "startup_stubs/fence_completion.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace x2w_startup {

struct ComputeSnapshot {
    enum class Part { argument, input, output_before, output_after, heap_map };
    UINT dispatch = 0;
    Part part = Part::argument;
    UINT slot = 0;
    bool material_feedback = false;
};

struct DrawDump {
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows{};
    std::uint64_t key{};
    UINT count{};
    DXGI_FORMAT format{};
    UINT index{};
    LONG frame{};
    bool mesh_statistics{};
    bool mesh_indirect{};
    bool mesh_cpu_arguments_readable{};
    std::array<UINT, 3> mesh_cpu_arguments{};
    std::uint64_t source_gpu_address{};
    std::uint64_t source_offset{};
    LONG64 trace_recording{};
    bool mesh_exports{};
    UINT mesh_input_mask{};
    UINT64 mesh_color_after{};  // Offset of the second texture copy, or zero for other probes.
    std::uintptr_t mesh_color_target{};
    bool compute_color{};
    bool material_feedback_color{};
    ComputeSnapshot compute_snapshot{};
    // Set for a one-texel history sample (X2W_DRAW_DUMP_PIXEL): the copy covers this pixel only and
    // the report reads one 32-bit word instead of writing a BMP.
    bool pixel{};
    UINT pixel_x{};
    UINT pixel_y{};
};

// A recorded copy belongs to a command-list recording until it is either reset
// or submitted. After submission the queue fence owns the completion decision.
class DrawReadbacks {
    struct Entry {
        ID3D12CommandList* recording;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        DrawDump dump;
    };
    static unsigned limit() {
        static const unsigned n = GetEnvironmentVariableW(L"X2W_SCENE_ARGUMENT_PROBE", nullptr, 0) ? 768 : 48;
        return n;
    }
    std::mutex mutex_;
    std::vector<Entry> entries_;
    unsigned consumed_ = 0;
    unsigned sequence_ = 0;
    bool mesh_color_claimed_ = false;
    bool material_feedback_color_claimed_ = false;
    std::array<std::uint64_t, 4> compute_color_keys_{};

    void clear_compute_color(std::uint64_t key)
    {
        const auto entry = std::find(compute_color_keys_.begin(), compute_color_keys_.end(), key);
        if (entry != compute_color_keys_.end()) *entry = 0;
    }

public:
    bool full()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size() + consumed_ >= limit();
    }

    bool claim_mesh_color(bool after_feedback = false)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& claimed = after_feedback ? material_feedback_color_claimed_ : mesh_color_claimed_;
        if (claimed) return false;
        claimed = true;
        return true;
    }

    void abandon_mesh_color(bool after_feedback = false)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        (after_feedback ? material_feedback_color_claimed_ : mesh_color_claimed_) = false;
    }

    bool claim_compute_color(std::uint64_t key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!key || std::find(compute_color_keys_.begin(), compute_color_keys_.end(), key) != compute_color_keys_.end())
            return false;
        const auto entry = std::find(compute_color_keys_.begin(), compute_color_keys_.end(), 0);
        if (entry == compute_color_keys_.end()) return false;
        *entry = key;
        return true;
    }

    void abandon_compute_color(std::uint64_t key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clear_compute_color(key);
    }

    bool record(ID3D12CommandList* list, DrawDump dump)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dump.mesh_color_after && entries_.size() + consumed_ >= limit()) return false;
        dump.index = ++sequence_;
        entries_.push_back({list, {}, std::move(dump)});
        return true;
    }

    // Test hook (startup_teardown_unload, #2572; the review of the ownership change asked for one):
    // enters one recorded copy exactly as execute() leaves it after a submit -- the readback buffer and
    // the queue fence that decides its completion -- without a command list, a queue or a draw. No real
    // path calls it. False when the capture budget is full.
    bool record_for_test(Microsoft::WRL::ComPtr<ID3D12Resource> buffer, Microsoft::WRL::ComPtr<ID3D12Fence> fence)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entries_.size() + consumed_ >= limit()) return false;
        DrawDump dump;
        dump.buffer = std::move(buffer);
        dump.index = ++sequence_;
        entries_.push_back({nullptr, std::move(fence), std::move(dump)});
        return true;
    }

    // Test hook: the object the first recorded entry owns, without adding a reference -- slot 0 the
    // readback buffer, 1 its fence. The fixture takes its own reference and watches it stay alone once
    // the module is unloaded. Null for an unknown slot or an empty cache.
    IUnknown* owned_for_test(unsigned slot)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& entry : entries_) {
            if (slot == 0 && entry.dump.buffer) return entry.dump.buffer.Get();
            if (slot == 1 && entry.fence) return entry.fence.Get();
        }
        return nullptr;
    }

    unsigned discard(ID3D12CommandList* list)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unsigned probes = 0;
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
            [&](const Entry& e) {
                if (!list || e.recording != list) return false;
                if (e.dump.compute_color) clear_compute_color(e.dump.key);
                else if (e.dump.material_feedback_color) material_feedback_color_claimed_ = false;
                else if (e.dump.mesh_color_after) mesh_color_claimed_ = false;
                if (!e.dump.mesh_statistics && !e.dump.mesh_exports && !e.dump.compute_snapshot.dispatch &&
                    !e.dump.rows && e.dump.count < 32) probes |= 1u << e.dump.count;
                return true;
            }), entries_.end());
        return probes;
    }

    template<class SubmissionTail>
    HRESULT execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, SubmissionTail tail)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto in_batch = [&](const Entry& entry) {
            return entry.recording && std::find(lists, lists + count, entry.recording) != lists + count;
        };
        queue->ExecuteCommandLists(count, lists);
        tail();
        if (std::none_of(entries_.begin(), entries_.end(), in_batch)) return S_OK;

        Microsoft::WRL::ComPtr<ID3D12Device> device;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        HRESULT hr = queue->GetDevice(IID_PPV_ARGS(&device));
        if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (SUCCEEDED(hr)) hr = queue->Signal(fence.Get(), 1);
        for (auto& entry : entries_) {
            if (!in_batch(entry)) continue;
            entry.recording = nullptr;
            // A signalling failure provides no safe point to read or release
            // submitted storage. Retain it within the same capture budget.
            if (SUCCEEDED(hr)) entry.fence = fence;
        }
        return hr;
    }

    HRESULT execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
    {
        return execute(queue, count, lists, [] {});
    }

    std::vector<DrawDump> take_completed()
    {
        std::vector<DrawDump> complete;
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            const auto state = fence_completion(it->fence ? it->fence->GetCompletedValue() : 0, 1);
            if (state == FenceCompletion::pending) {
                ++it;
                continue;
            }
            if (state == FenceCompletion::completed) {
                complete.push_back(std::move(it->dump));
                ++consumed_;
            }
            it = entries_.erase(it);
        }
        return complete;
    }

    // Lifetime boundary, same contract as the caches in startup_stubs/d3d12_teardown.h: a recorded copy and
    // its fence live for as long as this module is loaded, because a list that was resubmitted still holds
    // them. This object is a function-local static in draw_dumps(), so it is destroyed during the module's
    // CRT teardown. On process exit the display driver is already detached and a release there faults
    // inside it, so the references are detached; FreeLibrary keeps the process and the driver alive and
    // the entries release their objects normally. Each reference is accounted for on the path it took and,
    // with X2W_TEARDOWN_REPORT, reported as one x2w-teardown readbacks line.
    ~DrawReadbacks()
    {
        const bool detach = d3d12_process_terminating && !teardown_guard_disabled("readbacks");
        unsigned detached = 0, released = 0;
        for (auto& entry : entries_) {
            if (entry.dump.buffer) {
                if (detach) {
                    entry.dump.buffer.Detach();
                    ++detached;
                } else {
                    ++released;
                }
            }
            if (entry.fence) {
                if (detach) {
                    entry.fence.Detach();
                    ++detached;
                } else {
                    ++released;
                }
            }
        }
        teardown_report("readbacks", detached, released);
    }
};
}  // namespace x2w_startup
