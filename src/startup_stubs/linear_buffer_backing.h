#pragma once

// Opt-in backing for one ordinary linear buffer kind placed at a title address (#1914, #874):
// device slot 133 (CreatePlacedResourceX) with a buffer description, row-major or unknown layout,
// and initial state COMMON. The title writes it with the CPU and the GPU reads it (vertex, index,
// constant, shader-resource or indirect-argument data). X2W_D3D12_LINEAR_BUFFERS selects it:
//
//   unset or 0  the default: slot 133 keeps its backing (an existing heap cached by allocation
//               base for a private range, otherwise a committed default buffer that does not alias
//               the title memory and holds zeros). Nothing in this file runs.
//   1           share when the adapter, the extent and the use allow it, else copy, else keep the
//               default backing and record why.
//   copy        never share; copy, else keep the default backing and record why.
//
// XMem owns the title memory (identity, mapping, offsets, lifetime); this file owns the desktop
// backing and the fences that say when the GPU is done with it.
//
// Share. Only when D3D12_FEATURE_EXISTING_HEAPS reports support (queried once per device, before
// any open), the whole buffer lies in one committed private allocation (MEM_PRIVATE) at a 64 KiB-
// aligned offset, and the opened heap covers it. The heap is cached by allocation base, as the
// default backing caches it: while it is open the range cannot be released or decommitted
// (VirtualFree fails with error 87, measured in #1942), so a later allocation cannot appear at that
// base under it. Each opened heap gets a generation. The GPU reads and writes the title memory
// itself; nothing is copied.
//
// An XMem view (MEM_MAPPED) is not shared: a heap opened from a view keeps it mapped, and XMem's
// unmap of those pages then fails with error 87 (tests/linear_buffer_backing_check.cpp measures it).
// Desktop resources live for the process, so the title could never unmap or free those pages again.
// Sharing reports HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) for a view and the buffer is copied. A
// buffer across several allocations, or at an unaligned offset, reports E_INVALIDARG. Both are
// decided without a D3D12 call.
//
// Copy. A committed default-heap buffer whose bytes are refreshed from the title memory at each
// submission through a command-queue wrapper, before the title's lists execute, never at bind or
// record. Only the bytes that differ from the last upload are copied, through an upload staging
// buffer.
//
// Adoption. A placed buffer that already has a committed default backing (slot 133's placement when
// the title memory cannot be aliased) can be adopted for a read-only material view instead of being
// refused. The existing backing is reused, so adoption adds no default-heap VRAM; its first refresh
// copies the title range because nothing is known about the backing's bytes yet, and later
// submissions copy only the changed runs. Adoption is only for a range validated against the
// resource, whose backing has no recorded GPU write, and which the caller binds as an SRV. A recorded
// GPU write (copy or bound UAV) makes the desktop backing authoritative: refreshes stop, as
// they do for a copied placement. The caller tracks possible writes before adoption and owns
// placement, retention and range validation. This file owns the refresh and its fences. For
// Mesh86, the caller selects the adopted backings referenced by each submission.
//
// Every refresh runs on one internal COPY queue per device, which never waits on a title fence. A
// refresh's copy (staging -> backing) is executed there and signals an internal fence value; the
// buffer remembers the value of its last refresh. Every submission through a queue wrapper, on any
// queue type, first makes that queue Wait for the highest such value among the live copied buffers
// (when it has not completed yet). A consumer on any queue therefore runs after every refresh that
// was enqueued before it, wherever that refresh came from, so the bytes recorded as uploaded at
// enqueue are the bytes the consumer reads. A submission whose recording writes a copied buffer
// (gpu_written, below) is ordered behind that buffer's earlier refreshes by the same Wait.
//
// The refresh is ordered behind earlier GPU access too (the producer wait). Simultaneous access
// allows concurrent operations on one buffer from several queues only on disjoint ranges, so a copy
// into a backing must not overlap an earlier submission that still reads or writes it. After the
// title's lists, each queue wrapper signals a fence of its own (one per desktop queue); before a
// refresh's copy executes, the internal queue Waits for every such queue's latest value that has not
// completed (producer_waits in the totals). The wrappers cannot tell which buffers a submission
// reads (the title binds them by GPU virtual address in root arguments, views and descriptors), so
// every earlier submission counts as a user of every copied backing: the conservative choice.
//
// A submission whose refresh has no safe completion order is refused (unsafe_refresh_refusals,
// logged). That is the case when the refresh would have to wait for an earlier submission, on any
// queue including its own, that sits behind a title Wait (queue slot 17) or a list-memory gate that
// has not reached its value, or for a submission without a user fence value (its Signal failed). Waiting could
// deadlock: the fence may be signalled only by work that itself waits for this refresh (queue 1 waits on
// a fence that queue 2 signals after its lists, case xq.write; every later consumer waits for the
// refresh). Not waiting would let the copy overlap that read: a blocked queue is not known to stay
// blocked until the copy finishes, since another producer (the CPU, or another queue) may reach the
// fence while it runs. The decision is made under internal_mutex_, right before the refresh would be
// enqueued: nothing of the submission reaches the GPU, neither the refresh, nor the consumer Wait, nor
// the title's lists, nor the queue's user fence Signal after them (no value stands for lists that did
// not run). Bookkeeping stays as it was: the staging buffers and refresh list are free again, no
// buffer's upload record, refresh value, staleness or failure count changes, and a recorded copy's GPU
// write stays pending on its recording (list_copy.inl commits it only after an executed submission). The
// next submission compares the title memory with the same upload record and copies what still differs.
// The title's own Signal and Wait on its queues (slot 16 and any shape-dispatched Signal, slot 17) do not
// go through this file, so a later Signal still releases the earlier queue. A title Wait issued on the
// desktop queue past the wrapper is not seen, and that queue is waited for. A submission that has no
// changed bytes to refresh is never refused; it waits only for refreshes already enqueued, none of which
// waits for a blocked queue.
//
// The refusal is only as good as the record of which submissions sit behind which title Wait, and a
// title can call slot 17 and ExecuteCommandLists on one queue from two threads at once. Each queue's
// record therefore has an order lock (queue_order), so its title waits and user fence values are
// recorded in the order the desktop queue received them. Slot 17 holds it from the desktop Wait through
// note_title_wait; a submission holds it from the title's ExecuteCommandLists through after_submit's
// user fence Signal. Without it a submission could reach the desktop queue behind a Wait yet take its
// user value before that Wait was recorded, which would then count only later submissions as behind it:
// another queue's refresh would wait for the blocked submission instead of being refused. The lock is
// not held across the refresh (its staging waits and fixture pauses run without it), and nothing that
// waits on the CPU for the GPU runs under it, since a desktop Wait, ExecuteCommandLists and Signal only
// enqueue. The title's Signal (slot 16, or a shape-dispatched Signal) does not take it, so a queue whose
// submission was refused can still signal the fence its blocked peer waits on. The order is: a queue's
// order lock, then draw_lock and allocator_lock (render mode), then mutex_; mutex_ is never held while it
// is taken (queue_order looks the lock up under mutex_ and takes it after releasing mutex_). A refresh
// decision that runs while a Wait on another queue has been enqueued but not yet recorded is still safe:
// that Wait precedes only submissions whose user value is not yet assigned, and a refresh waits only for
// values already assigned.
//
// A staging buffer is reused only after the internal fence value of the copy that read it has
// completed (title fences do not matter: only that copy reads it). If the internal queue or its fence
// cannot be created, the copy cannot order its consumers: placements keep the default backing and
// record the refusal (below).
//
// Where neither path can keep its guarantees, slot 133 keeps the default backing and returns what it
// returns without this switch. A title on the console does not see CreatePlacedResourceX fail, so a
// failed call would be a new failure (a title run that took the null object faulted at 1.76 s). The
// refusal is recorded instead: in the slot 133 log line ("kept default backing: linear refusal
// 0x..."), in x2w_d3d12_linear_buffer_info (path 3 and refusal_hr) and in the totals (kept_default,
// last_refusal_hr). The refusals:
//   - a GPU-written use (ALLOW_UNORDERED_ACCESS) that cannot be shared: the copy has no point at which
//     GPU writes reach the title memory. refusal_hr is the sharing HRESULT, or DXGI_ERROR_UNSUPPORTED
//     when sharing was not attempted (X2W_D3D12_LINEAR_BUFFERS=copy).
//   - no internal refresh queue or fence (X2W_TEST_SUBMIT_FENCE_FAIL=1 gives E_NOT_VALID_STATE, else
//     the HRESULT of creating them): consumers could not be ordered behind refreshes.
//   - the copy's default buffer cannot be created: that HRESULT.
//   - the XMem lease path is on (X2W_MESH86_XMEM_SRV or X2W_MESH_INDIRECT_XMEM) and the placement is one
//     it takes: XMem pages (MEM_MAPPED) with console flags 0, kept as the default copied placement that
//     the lease path mirrors and publishes. HRESULT_FROM_WIN32(ERROR_BUSY): deferred to that owner, so
//     the two never back one placement.
//
// Title memory is read twice per refresh: compared with the last upload under mutex_ (after a probe),
// then staged without it. Every live copied buffer is snapshotted, not only those the submitted lists
// read (the wrappers cannot tell), so the title may release one on another thread in between and free
// or unmap its pages. Its memory is probed again right before it is staged, and staged under a fault
// guard: a buffer that is gone is skipped and counted (unreadable), a read that faults anyway is
// counted (copy_faults) and fails that buffer's refresh. A buffer released after the snapshot whose
// pages are still there is staged for that submission, which may read it.
//
// Apart from the unsafe refresh above, nothing is refused at submit: holding back a submission can
// leave a title waiting on its fences. When a copied buffer's refresh cannot be staged (a staging
// buffer or refresh list cannot be created, or the pool stays full of buffers in flight past a 5 s
// wait: DXGI_ERROR_WAS_STILL_DRAWING), the title's lists run with the backing's last upload. The
// buffer is marked stale until a later refresh succeeds; the HRESULT is logged (the first few times)
// and kept in the buffer's info and the totals (refresh_failures, last_refresh_hr).
//
// A copied buffer that a recorded copy writes (list CopyBufferRegion or CopyResource, list_copy.inl)
// keeps the GPU's bytes once that recording is submitted: it is no longer refreshed. The title memory
// never receives those bytes, and a later refresh that spans them would copy the title's older bytes
// over them. This is what the default backing does for such a buffer; info and totals report it
// (gpu_written). Until the submission the write is pending on the recording, with the texture writes
// of list_copy.inl: a Reset or a failed Close drops it, and the buffer stays refreshed. The recording's
// own submission still refreshes it first (its queue waits for that refresh, then the copy runs).
//
// Fixtures only:
//   X2W_TEST_EXISTING_HEAPS_UNSUPPORTED=1  the feature query reports no support (an adapter such as
//                                          Intel Gen9 reports EXISTING_HEAPS = 0).
//   X2W_TEST_LINEAR_BUFFER_MUTANT=<name>   removes one guarantee, for negative controls:
//     skip-refresh     the copy is taken at placement (bind) and never refreshed at submit
//     reuse-early      a staging buffer is reused without waiting for its fence
//     copy-gpu-writes  the copy path accepts a GPU-written use
//     ignore-feature   sharing is attempted although the feature query reports no support
//     refusal-silent   a kept default backing is not reported (no log text, info or totals)
//     hold-lock        the wait for a full staging pool keeps mutex_ held (other callers block)
//     skip-consumer-wait  submissions do not Wait for the internal fence (consumers race refreshes)
//     refresh-gpu-written  a copied buffer that a recorded copy wrote is still refreshed
//     gpuw-at-record   the buffer stops being refreshed when the copy is recorded, not when it is submitted
//     skip-producer-wait  a refresh does not Wait for earlier submissions (it may overwrite a backing in use)
//     publish-out-of-order  an older refresh's span is applied to `uploaded` after a newer one's
//     copy-after-retire  the title memory is not probed again right before it is staged (the fault guard
//                      then catches the read of a released buffer's freed pages)
//     accept-unsafe-refresh  a refresh with no safe completion order is enqueued without waiting for the
//                      blocked queue instead of refusing the submission (its copy may overlap that read)
//     unlocked-title-wait  queue slot 17 does not take the queue's order lock (a submission on another
//                      thread can take its user value between the desktop Wait and its record)
//   x2w_d3d12_linear_buffer_test_pause      parks the next refresh at one point (before staging, after
//                                          staging, after its copy executed), so a fixture can order two
//                                          threads' refreshes or release a buffer while one is parked;
//                                          or the next title Wait between the desktop Wait and its record
//   x2w_d3d12_linear_buffer_internal_queue  returns the internal queue, so a fixture can hold refreshes
//   X2W_TEST_LINEAR_STAGING_LIMIT=<n>      the staging pool holds n buffers instead of 2048
//   X2W_TEST_LINEAR_REFRESH_FAIL=<n>       staging requests 2, 2 + n, 2 + 2n, ... fail with E_OUTOFMEMORY
//   X2W_TEST_LINEAR_STAGING_ALLOC_OOM=1    the second native staging allocation fails once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "startup_stubs/linear_buffer_report.h"
#include "startup_stubs/local_log.h"
#include "startup_stubs/memory_srv_buffer.h"
#include "startup_stubs/placed_buffer_range.h"
#include "startup_stubs/resource_budget.h"
#include "startup_stubs/xmem_section_buffer.h"
#include "xmem_mapped_snapshot.h"

namespace x2w_startup {

enum class LinearBufferMode { off, automatic, copy };

inline LinearBufferMode linear_buffer_mode()
{
    static const LinearBufferMode mode = [] {
        const DWORD saved = GetLastError();
        char value[16]{};
        const DWORD n = GetEnvironmentVariableA("X2W_D3D12_LINEAR_BUFFERS", value, sizeof(value));
        SetLastError(saved);
        if (!n || n >= sizeof(value)) return LinearBufferMode::off;
        if (std::strcmp(value, "1") == 0) return LinearBufferMode::automatic;
        if (_stricmp(value, "copy") == 0) return LinearBufferMode::copy;
        return LinearBufferMode::off;
    }();
    return mode;
}

namespace linear_detail {
inline bool mutant(const char* name)
{
    static char value[32] = {};
    static const bool read = [] {
        const DWORD saved = GetLastError();
        const DWORD n = GetEnvironmentVariableA("X2W_TEST_LINEAR_BUFFER_MUTANT", value, sizeof(value));
        if (n >= sizeof(value)) value[0] = 0;
        SetLastError(saved);
        return true;
    }();
    (void)read;
    return value[0] && std::strcmp(value, name) == 0;
}
inline bool existing_heaps_forced_off()
{
    static const bool on = x2w_local::env_on("X2W_TEST_EXISTING_HEAPS_UNSUPPORTED");
    return on;
}
inline unsigned refresh_fault_period()
{
    static const unsigned period = [] {
        const DWORD saved = GetLastError();
        char value[16]{};
        const DWORD n = GetEnvironmentVariableA("X2W_TEST_LINEAR_REFRESH_FAIL", value, sizeof(value));
        SetLastError(saved);
        return n && n < sizeof(value) ? static_cast<unsigned>(std::strtoul(value, nullptr, 10)) : 0u;
    }();
    return period;
}
inline bool submit_fence_forced_off()
{
    static const bool on = GetEnvironmentVariableW(L"X2W_TEST_SUBMIT_FENCE_FAIL", nullptr, 0) != 0;
    return on;
}
// Copies title memory that may have been freed or unmapped since it was probed: false on an access
// violation or an in-page error instead of a fault in the DLL.
inline bool guarded_copy(void* to, const void* from, std::size_t bytes) noexcept
{
    return x2w_local::guarded_memcpy(to, from, bytes, false);
}
inline D3D12_RESOURCE_DESC buffer(UINT64 width, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = width;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

struct StagingUse {
    static constexpr UINT64 pending = ~UINT64{0};
    UINT64 value = 0;
    UINT64 last_used = 0;
    bool referenced = false;

    void reserve() { value = pending; referenced = false; }
    void record_read() { referenced = true; }
    void finish(bool executed, UINT64 signalled, UINT64 now)
    {
        value = executed && referenced ? (signalled ? signalled : pending) : 0;
        last_used = now;
    }
    bool ready(UINT64 completed) const
    {
        return completed != pending && value != pending && value <= completed;
    }
    bool idle(UINT64 completed, UINT64 now, UINT64 idle_for) const
    {
        return ready(completed) && now >= last_used && now - last_used >= idle_for;
    }
};
}  // namespace linear_detail

class LinearBuffers {
    struct Copied;
    struct Staging;
    struct RefreshList;
    struct RefreshWork;

public:
    enum Path : std::uint32_t { shared_path = 1, copied_path = 2, kept_default_path = 3 };
    enum Use : std::uint32_t { gpu_read = 1, gpu_written = 2 };
    using ReadWindow = std::pair<UINT64, UINT64>; // begin, exclusive end
    using RefreshWrite = void (*)(ID3D12Resource*, UINT64 offset, UINT64 bytes);
    struct LeasedRead {
        XMemReadPage pin;
        Microsoft::WRL::ComPtr<ID3D12Resource> backing;
        LinearBuffers* owner = nullptr;
        ULONG_PTR guest_page = 0;
        ~LeasedRead() { if (owner) owner->discard(backing.Get()); }
    };
    struct ReadSelection {
        UINT64 title = 0;
        std::vector<ReadWindow> ranges;
        std::shared_ptr<LeasedRead> lease;
    };
    using ReadWindows = std::unordered_map<ID3D12Resource*, ReadSelection>;

    class GateSnapshot {
    public:
        ID3D12Resource* single_source() const noexcept
        {
            return sealed_ && sources_.size() == 1 ? sources_.front().resource : nullptr;
        }

    private:
        friend class LinearBuffers;
        enum class Baseline { whole, page, complement };
        struct Span {
            ReadWindow range;
            Baseline baseline;
        };
        struct Source {
            ID3D12Resource* resource;
            std::shared_ptr<Copied> copy;
            std::shared_ptr<LeasedRead> lease;
            std::vector<Span> spans;
            std::vector<ULONG64> physical;
            std::vector<ReadWindow> gpu_ranges;
            bool windowed = false;
            UINT64 refreshes = 0, failures = 0;
        };
        std::vector<Source> sources_;
        X2WXMemWritebackScope scope_ = nullptr;
        UINT64 recorded_bytes_ = 0;
        const char* unavailable_ = "no selected source ledger";
        bool possible_ = true;
        bool sealed_ = false;
    };
    enum class GateRepair { retry, complete, failed, source_changed };

    static void add_read_window(ReadWindows& selected, ID3D12Resource* resource, UINT64 title, ReadWindow window,
                                const std::shared_ptr<LeasedRead>& lease = {})
    {
        auto& entry = selected[resource];
        entry.title = title;
        if (lease) entry.lease = lease;
        join_window(entry.ranges, window);
    }

private:
    static void join_window(std::vector<ReadWindow>& ranges, ReadWindow window)
    {
        const auto first = std::lower_bound(ranges.begin(), ranges.end(), window.first,
            [](const ReadWindow& existing, UINT64 begin) { return existing.second < begin; });
        auto last = first;
        while (last != ranges.end() && last->first <= window.second) {
            window.first = (std::min)(window.first, last->first);
            window.second = (std::max)(window.second, last->second);
            ++last;
        }
        if (first == last) ranges.insert(first, window);
        else {
            *first = window;
            ranges.erase(first + 1, last);
        }
    }

public:
    // The kind this file handles. Anything else keeps the default backing.
    static bool eligible(const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES initial_state)
    {
        return linear_buffer_mode() != LinearBufferMode::off && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
               (desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR || desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) &&
               desc.Width && initial_state == D3D12_RESOURCE_STATE_COMMON;
    }

    // The refusal recorded for a placement that another owner takes: the XMem lease path, which takes
    // the default (copied) placements of XMem pages whose console flags are 0 while it is on.
    static constexpr HRESULT lease_deferral = HRESULT_FROM_WIN32(ERROR_BUSY);
    static HRESULT defer(bool uav, X2wLinearBufferInfo* report)
    {
        *report = X2wLinearBufferInfo{};
        report->use = uav ? gpu_written : gpu_read;
        report->feature_hr = S_FALSE;
        report->share_hr = S_FALSE;
        report->path = kept_default_path;
        report->refusal_hr = lease_deferral;
        return lease_deferral;
    }

    // False under the refusal-silent mutant: a kept default backing is then not reported anywhere.
    static bool report_refusals() { return !linear_detail::mutant("refusal-silent"); }

    // Slot 133 for an eligible buffer. range is measure_placed_buffer's answer for (address, width) and
    // uav says whether the desktop flags keep ALLOW_UNORDERED_ACCESS. On success *out holds the
    // desktop resource and *shared whether it aliases the title memory; a shared one's heap budget
    // (X2W_D3D12_BUDGET, or null) is in *backing_budget. A failure is a refusal: the caller keeps the
    // default backing and passes *report (path kept_default_path) to kept_default().
    HRESULT place(ID3D12Device* device, void* address, UINT64 width, bool uav, const PlacedBufferRange& range,
                  ID3D12Resource** out, bool* shared, x2w_budget::Ticket** backing_budget, X2wLinearBufferInfo* report)
    {
        *out = nullptr;
        *shared = false;
        *backing_budget = nullptr;
        std::lock_guard lock(mutex_);
        ++totals_.placements;
        Record record{};
        record.info.use = uav ? gpu_written : gpu_read;
        record.info.feature_hr = S_FALSE;
        record.info.share_hr = S_FALSE;
        PlacedBufferRange local_range = range;
        UINT64 offset = static_cast<UINT64>(static_cast<char*>(address) - static_cast<char*>(local_range.base));
        ID3D12Resource* resource = nullptr;
        if (linear_buffer_mode() == LinearBufferMode::automatic) {
            static const bool cap_existing_heap = x2w_local::env_on("X2W_D3D12_CAP_EXISTING_HEAP");
            record.info.feature_hr = feature(device);
            const bool allowed = SUCCEEDED(record.info.feature_hr) || linear_detail::mutant("ignore-feature");
            if (allowed && !local_range.covered && !local_range.region_info && local_range.type == MEM_PRIVATE &&
                can_commit_lazy_placed_buffer(address, width, cap_existing_heap ? unplaced_max_span : 0)) {
                x2w_local::commit_lazy_block(address);
                if (measure_placed_buffer(address, width, local_range))
                    offset = static_cast<UINT64>(static_cast<char*>(address) - static_cast<char*>(local_range.base));
                else
                    local_range.covered = false;
            }
            if (!allowed)
                record.info.share_hr = record.info.feature_hr;
            else if (!local_range.covered || (offset & 0xFFFF))
                record.info.share_hr = E_INVALIDARG;  // decided without D3D12: each failed open throws in D3D12Core
            else if (local_range.type == MEM_MAPPED)
                record.info.share_hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);  // an open heap would pin the view
            else if (local_range.type != MEM_PRIVATE)
                record.info.share_hr = E_INVALIDARG;
            else if (cap_existing_heap && !unplaced_existing_heap_allowed(allocation_bytes(local_range.base)))
                record.info.share_hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
            else
                record.info.share_hr = share(device, local_range, offset, width, uav, &resource,
                                             &record.info.heap_generation, backing_budget);
        }
        HRESULT hr = S_OK;
        if (SUCCEEDED(record.info.share_hr) && record.info.share_hr != S_FALSE) {
            record.info.path = shared_path;
            ++totals_.shared;
        } else if (uav && !linear_detail::mutant("copy-gpu-writes")) {
            hr = record.info.share_hr == S_FALSE ? DXGI_ERROR_UNSUPPORTED : record.info.share_hr;
        } else if (const HRESULT internal = linear_detail::submit_fence_forced_off() ? E_NOT_VALID_STATE : internal_ready(device);
                   FAILED(internal)) {
            hr = internal;
        } else {
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            const auto desc = linear_detail::buffer(width, uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                                               : D3D12_RESOURCE_FLAG_NONE);
            hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_PPV_ARGS(&resource));
            if (SUCCEEDED(hr)) {
                try {
                    record.copy = std::make_shared<Copied>();
                    record.copy->title = static_cast<const unsigned char*>(address);
                    record.copy->bytes = width;
                    if (linear_detail::mutant("skip-refresh")) {
                        // Mutant: the bytes at placement are what every submission gets.
                        const std::size_t readable = x2w_local::probe_readable(reinterpret_cast<std::uintptr_t>(address),
                                                                               static_cast<std::size_t>(width));
                        record.copy->bound.assign(record.copy->title, record.copy->title + readable);
                        record.copy->bound.resize(static_cast<std::size_t>(width));
                    }
                } catch (const std::bad_alloc&) {
                    resource->Release();
                    resource = nullptr;
                    hr = E_OUTOFMEMORY;
                }
            }
            if (SUCCEEDED(hr)) {
                record.info.path = copied_path;
                ++totals_.copied;
            }
        }
        if (SUCCEEDED(hr)) {
            record.info.backing = resource;
            try {
                records_.emplace(resource, std::move(record));
            } catch (const std::bad_alloc&) {
                hr = E_OUTOFMEMORY;
                --(record.info.path == shared_path ? totals_.shared : totals_.copied);
            }
        }
        if (FAILED(hr)) {
            if (resource) resource->Release();
            *backing_budget = nullptr;
            record.info.path = kept_default_path;
            record.info.refusal_hr = hr;
            record.info.backing = nullptr;
            if (report) *report = record.info;
            return hr;
        }
        const auto& stored = records_.at(resource).info;
        if (report) *report = stored;
        const bool is_shared = stored.path == shared_path;
        *out = resource;
        *shared = is_shared;
        return S_OK;
    }

    // Slot 133 kept the default backing for a refused placement: record why, for this resource.
    void kept_default(ID3D12Resource* resource, const X2wLinearBufferInfo& report)
    {
        if (!report_refusals()) return;
        std::lock_guard lock(mutex_);
        ++totals_.kept_default;
        totals_.last_refusal_hr = report.refusal_hr;
        try {
            Record record{};
            record.info = report;
            record.info.path = kept_default_path;
            record.info.backing = resource;
            records_.insert_or_assign(resource, std::move(record));
        } catch (const std::bad_alloc&) {
        }
    }

    // A placed material view resolved a buffer whose desktop backing does not alias title memory and
    // whose range has no recorded GPU producer. Adopt that existing backing for refresh at submit:
    // no new default-heap resource is created, and the first refresh establishes the authoritative
    // copy from the title bytes. S_FALSE: this resource is shared/aliased, so no refresh is needed.
    // Failure: the caller refuses the material view.
    HRESULT adopt(ID3D12Device* device, ID3D12Resource* resource, const void* title, UINT64 bytes,
                  X2wLinearBufferInfo* report, UINT64 window_offset = 0, UINT64 window_bytes = 0,
                  bool preserve_gpu_dwords = false, bool private_read_mirror = false, DWORD source_type = 0)
    {
        if (report) *report = X2wLinearBufferInfo{};
        if (!device || !resource || !title || !bytes || window_offset > bytes ||
            window_bytes > bytes - window_offset || (preserve_gpu_dwords && (window_bytes || bytes % 4)) ||
            (private_read_mirror && (window_bytes || preserve_gpu_dwords)))
            return E_INVALIDARG;
        const auto desc = resource->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || bytes > desc.Width) return E_INVALIDARG;
        const auto readable = [&](UINT64 offset, UINT64 length) {
            return x2w_local::probe_readable(reinterpret_cast<std::uintptr_t>(title) + offset,
                                             static_cast<std::size_t>(length)) >= length;
        };
        const auto readable_window = [&] {
            if (!window_bytes) return readable(0, bytes);
            const auto start = window_offset & ~(read_page_bytes - 1);
            const auto last = window_offset + window_bytes - 1;
            const auto end = last + (std::min)(bytes - last, read_page_bytes - last % read_page_bytes);
            return readable(start, end - start);
        };
        std::lock_guard lock(mutex_);
        // A submitted GPU write on a backing that was not tracked yet makes its desktop bytes
        // authoritative; refreshing it from title memory would overwrite them. Fail closed.
        if ((!private_read_mirror && untracked_gpu_write_overflow_) || untracked_gpu_writes_.count(resource)) {
            if (report) {
                report->path = kept_default_path;
                report->refusal_hr = E_INVALIDARG;
                report->backing = resource;
            }
            return E_INVALIDARG;
        }
        if (const auto found = records_.find(resource); found != records_.end()) {
            if (found->second.info.path == shared_path) {
                if (report) *report = found->second.info;
                return S_FALSE;
            }
            if (Copied* copy = found->second.copy.get()) {
                if (!copy->live || copy->gpu_written || (preserve_gpu_dwords && !copy->gpu_copy_ranges.empty()) ||
                    copy->title != title || copy->bytes != bytes ||
                    copy->private_read_mirror != private_read_mirror)
                    return E_INVALIDARG;
                if (private_read_mirror) return S_OK;
                if (copy->windowed_read && window_bytes) {
                    if (!readable_window()) return E_INVALIDARG;
                    try {
                        add_read_window(*copy, window_offset, window_bytes);
                    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
                } else if (copy->windowed_read) {
                    if (!readable(0, bytes)) return E_INVALIDARG;
                    copy->windowed_read = false;
                    copy->read_pages.clear();
                }
                copy->preserve_gpu_dwords |= preserve_gpu_dwords;
                if (!found->second.info.adopted) {
                    found->second.info.adopted = 1;
                    ++totals_.adopted;
                }
                adopted_.store(true);
                if (report) *report = found->second.info;
                return S_OK;
            }
        }
        if (!private_read_mirror && !readable_window()) return E_INVALIDARG;
        HRESULT internal = linear_detail::submit_fence_forced_off() ? E_NOT_VALID_STATE : internal_ready(device);
        if (SUCCEEDED(internal) && private_read_mirror && internal_device_ != device) internal = E_INVALIDARG;
        if (FAILED(internal)) {
            if (report) {
                report->path = kept_default_path;
                report->refusal_hr = internal;
                report->backing = resource;
            }
            return internal;
        }
        Record record{};
        record.info.use = gpu_read;
        record.info.path = copied_path;
        record.info.refusal_hr = S_OK;
        record.info.feature_hr = S_FALSE;
        record.info.share_hr = S_FALSE;
        record.info.backing = resource;
        record.info.adopted = 1;
        try {
            record.copy = std::make_shared<Copied>();
            record.copy->title = static_cast<const unsigned char*>(title);
            record.copy->bytes = bytes;
            record.copy->windowed_read = window_bytes != 0 || private_read_mirror;
            record.copy->private_read_mirror = private_read_mirror;
            record.copy->source_type = source_type;
            if (private_read_mirror) record.copy->mirror = resource;
            record.copy->preserve_gpu_dwords = preserve_gpu_dwords;
            if (window_bytes) add_read_window(*record.copy, window_offset, window_bytes);
            if (linear_detail::mutant("skip-refresh")) {
                // Negative control: the bytes at adoption are all every submission gets.
                record.copy->bound.resize(static_cast<std::size_t>(bytes));
                if (!x2w_local::guarded_memcpy(record.copy->bound.data(), title, static_cast<std::size_t>(bytes), false))
                    return E_INVALIDARG;
            }
            records_.insert_or_assign(resource, std::move(record));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        ++totals_.adopted;
        adopted_.store(true);
        if (x2w_local::first_calls(adopt_logged_, 8))
            x2w_local::logf("x2w-d3d12 linear buffer %p: adopted its existing placed backing for material refresh, "
                            "%llu bytes", static_cast<void*>(resource), static_cast<unsigned long long>(bytes));
        if (report) *report = records_.at(resource).info;
        return S_OK;
    }

    // A queue submission (or a title wait) can name an adopted or copied backing. Once true, queue
    // submissions and slot 17 waits take the per-queue order lock for the process lifetime, so a
    // wait recorded after the first adoption is still ordered with submissions.
    bool ever_active() const { return adopted_.load() || linear_buffer_mode() != LinearBufferMode::off; }

    bool has_preserved_compute_uav(ID3D12Resource* resource)
    {
        std::lock_guard lock(mutex_);
        const auto it = records_.find(resource);
        return it != records_.end() && it->second.copy && it->second.copy->live &&
               it->second.copy->preserve_gpu_dwords;
    }

    ULONG_PTR writeback_address(ID3D12Resource* resource, UINT64 offset, UINT64 bytes)
    {
        std::lock_guard lock(mutex_);
        const auto it = records_.find(resource);
        if (it == records_.end() || !it->second.copy) return 0;
        return writable_copy_address(*it->second.copy, offset, bytes);
    }

    bool publish_writeback(ID3D12Resource* resource, UINT64 offset, UINT64 bytes, ULONG_PTR address,
                           const unsigned char* before, const unsigned char* after,
                           X2WXMemWritebackScope scope, std::vector<ULONG64>& identities)
    {
        if (!std::memcmp(before, after, static_cast<std::size_t>(bytes))) return true;
        std::lock_guard lock(mutex_);
        const auto it = records_.find(resource);
        if (it == records_.end() || !it->second.copy) return false;
        auto& copy = *it->second.copy;
        if (writable_copy_address(copy, offset, bytes) != address || !address) return false;
        struct Merge {
            unsigned char* title;
            unsigned char* uploaded;
            const unsigned char* before;
            const unsigned char* after;
            std::size_t bytes;
            bool success = false;
        } merge{reinterpret_cast<unsigned char*>(address),
                copy.uploaded.size() == copy.bytes ? copy.uploaded.data() + offset : nullptr,
                before, after, static_cast<std::size_t>(bytes)};
        const auto apply = +[](void* context) {
            auto& m = *static_cast<Merge*>(context);
            m.success = merge_gpu_words(m.title, m.uploaded, m.before, m.after, m.bytes);
        };
        if (scope)
            return scope(address, merge.bytes, identities.data(), identities.size(), apply, &merge) && merge.success;
        if (!x2w_local::committed_writable(merge.title, merge.bytes)) return false;
        apply(&merge);
        return merge.success;
    }

    // This resource has an adopted or copied backing that a later GPU write must stop refreshing.
    bool watching(ID3D12Resource* resource)
    {
        std::lock_guard lock(mutex_);
        const auto found = records_.find(resource);
        return found != records_.end() && found->second.copy && found->second.copy->live &&
               !found->second.copy->gpu_written;
    }

    // The desktop backing holds bytes a submitted GPU command wrote; title memory is stale from then on.
    bool written_by_gpu(ID3D12Resource* resource)
    {
        std::lock_guard lock(mutex_);
        const auto found = records_.find(resource);
        return found != records_.end() && found->second.copy && found->second.copy->gpu_written;
    }

    // A submitted recording writes the backing of `resource` (list_copy.inl, after its ExecuteCommandLists):
    // Known submitted copies into an adopted material backing protect their
    // exact destination. Other callers keep the conservative whole-buffer rule.
    void note_gpu_write(ID3D12Resource* resource, UINT64 offset = 0, UINT64 bytes = 0)
    {
        if (linear_detail::mutant("refresh-gpu-written")) return;
        std::lock_guard lock(mutex_);
        const auto found = records_.find(resource);
        if (found == records_.end() || !found->second.copy) {
            // The backing is not tracked yet. Remember the submitted write so a later adoption
            // refuses instead of refreshing the GPU's bytes from stale title memory.
            if (untracked_gpu_writes_.size() >= (1u << 16)) {
                untracked_gpu_write_overflow_ = true;
            } else {
                try {
                    untracked_gpu_writes_.insert(resource);
                } catch (const std::bad_alloc&) {
                    untracked_gpu_write_overflow_ = true;
                }
            }
            return;
        }
        auto& copy = *found->second.copy;
        if (copy.gpu_written) return;
        if (found->second.info.adopted && copy.live && !copy.private_read_mirror && !copy.preserve_gpu_dwords &&
            bytes && offset <= copy.bytes && bytes <= copy.bytes - offset) {
            const auto known = std::lower_bound(copy.gpu_copy_ranges.begin(), copy.gpu_copy_ranges.end(), offset,
                [](const ReadWindow& range, UINT64 start) { return range.second <= start; });
            if (known != copy.gpu_copy_ranges.end() && known->first <= offset && offset + bytes <= known->second) return;
            try {
                const bool first_copy = copy.gpu_copy_ranges.empty();
                join_window(copy.gpu_copy_ranges, {offset, offset + bytes});
                if (first_copy) {
                    std::vector<unsigned char>().swap(copy.uploaded);
                    for (auto& [page, baseline] : copy.read_pages) std::vector<unsigned char>().swap(baseline);
                } else {
                    auto stale = copy.cpu_spans.lower_bound({offset, 0});
                    if (stale != copy.cpu_spans.begin() && std::prev(stale)->first.second > offset) --stale;
                    while (stale != copy.cpu_spans.end() && stale->first.first < offset + bytes)
                        stale = copy.cpu_spans.erase(stale);
                }
                return;
            } catch (const std::bad_alloc&) {
                // Without a complete union we cannot refresh this backing safely.
            }
        }
        copy.gpu_written = true;
        ++totals_.gpu_written;
        if (x2w_local::first_calls(gpu_write_logged_, 8))
            x2w_local::logf("x2w-d3d12 linear buffer %p: a recorded copy writes it; it keeps the GPU's bytes and is no "
                            "longer refreshed from title memory", static_cast<void*>(resource));
    }

    bool submitted_gpu_write(ID3D12Resource* resource)
    {
        std::lock_guard lock(mutex_);
        const auto found = records_.find(resource);
        if (found != records_.end() && found->second.copy) return found->second.copy->gpu_written;
        return untracked_gpu_write_overflow_ || untracked_gpu_writes_.count(resource);
    }

    // The resource never reached the title and is about to be released.
    void discard(ID3D12Resource* resource)
    {
        std::lock_guard lock(mutex_);
        records_.erase(resource);
        untracked_gpu_writes_.erase(resource);
    }

    // The title released the resource: its memory is not read again. The desktop backing stays (as
    // every wrapper's does); a shared one keeps its heap.
    void retire(ID3D12Resource* resource)
    {
        std::lock_guard lock(mutex_);
        untracked_gpu_writes_.erase(resource);
        const auto found = records_.find(resource);
        if (found == records_.end() || !found->second.copy) return;
        found->second.copy->live = false;
        std::vector<unsigned char>().swap(found->second.copy->uploaded);
        found->second.copy->read_pages.clear();
        found->second.copy->cpu_spans.clear();
    }

    // Test the selected CPU ranges without observing their bytes before a
    // list's wait. A producer can still change those bytes before signalling.
    bool may_need_submit_refresh(const std::unordered_set<ID3D12Resource*>& material, const ReadWindows& windows)
    {
        std::lock_guard lock(mutex_);
        if (!internal_queue_) return false;
        for (const auto& [resource, record] : records_) {
            const auto& copy = record.copy;
            if (!copy || !copy->live || copy->gpu_written || !submit_selects_copy(resource, record, material, windows)) continue;
            if (submit_reads_cpu(resource, *copy, windows)) return true;
        }
        return false;
    }

    // Before the title's lists are executed on queue (the contract's copy point): refreshes every live
    // copied buffer whose title bytes changed, on the internal queue, then makes queue wait for every
    // refresh of a live copied buffer that has not landed yet. A buffer whose refresh fails keeps its last
    // upload and is marked stale; the submission still runs. False: the refresh has no safe completion
    // order (see the producer wait above) and the submission is refused: nothing was enqueued, and the
    // caller must neither execute the title's lists nor call after_submit or commit their GPU writes.
    // Mixed GPU writers use the material submission lock across refresh and consumer enqueue.
    //
    // mutex_ is held only to read and publish state: the work is snapshotted under it, then staging
    // is taken (and, with the pool full, its fence waited for), filled, recorded and executed without
    // it, and the results are published under it again. A release() or another queue's submission
    // therefore never waits behind a fence wait or ExecuteCommandLists here. internal_mutex_ only
    // keeps the internal queue's ExecuteCommandLists and Signal in fence-value order (and the refusal
    // decision next to them).
    [[nodiscard]] bool before_submit(ID3D12CommandQueue* queue,
        const std::unordered_set<ID3D12Resource*>& material = {}, const ReadWindows& windows = {},
        RefreshWrite on_write = nullptr, bool allow_cpu_snapshot = true, GateSnapshot* proof = nullptr)
    {
        trim_staging();
        const auto selected = [&](ID3D12Resource* resource, const Record& record) {
            return submit_selects_copy(resource, record, material, windows);
        };
        std::vector<RefreshWork> work;
        bool needs_copy_order = false;
        {
            std::lock_guard lock(mutex_);
            ++totals_.submissions;
            bool any = false;
            for (auto& [resource, record] : records_) any |= record.copy && record.copy->live;
            if (!any || !internal_queue_) return true;
            for (auto& [resource, record] : records_) {
                const std::shared_ptr<Copied>& copy = record.copy;
                if (!copy || !copy->live || copy->gpu_written || !selected(resource, record)) continue;
                if (!allow_cpu_snapshot && submit_reads_cpu(resource, *copy, windows)) return false;
                if (proof && proof->possible_ && submit_reads_cpu(resource, *copy, windows)) {
                    try {
                        proof->possible_ = remember_gate_source(*proof, resource, copy, windows);
                    } catch (const std::bad_alloc&) {
                        proof->unavailable_ = "could not retain source metadata";
                        proof->possible_ = false;
                    }
                }
                const std::size_t bytes = static_cast<std::size_t>(copy->bytes);
                const unsigned char* source = copy->bound.empty() ? copy->title : copy->bound.data();
                if (!copy->gpu_copy_ranges.empty()) {
                    needs_copy_order = true;
                    const auto first = work.size();
                    std::array<unsigned char, read_page_bytes> stable;
                    const auto stage_complement = [&](UINT64 page) {
                        const UINT64 end = page + (std::min)(read_page_bytes, copy->bytes - page);
                        return visit_unwritten(copy->gpu_copy_ranges, page, end, [&](UINT64 begin, UINT64 limit) {
                            const auto length = static_cast<std::size_t>(limit - begin);
                            if (!linear_detail::guarded_copy(stable.data(), source + begin, length)) return false;
                            const auto prior = copy->cpu_spans.find({begin, limit});
                            if (prior != copy->cpu_spans.end() && prior->second.size() == length &&
                                !std::memcmp(prior->second.data(), stable.data(), length)) return true;
                            work.push_back({resource, copy, source, begin, length, nullptr,
                                            S_OK, false, false, true, false, 0, true, true});
                            return true;
                        });
                    };
                    try {
                        bool readable = true;
                        if (copy->windowed_read) {
                            for (const auto& [page, baseline] : copy->read_pages)
                                if (!(readable = stage_complement(page))) break;
                        } else {
                            for (UINT64 page = 0; page < bytes; page += read_page_bytes)
                                if (!(readable = stage_complement(page))) break;
                        }
                        if (!readable) {
                            refresh_failed(resource, *copy, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                            return false;
                        }
                        if (work.size() == first) copy->stale = false;
                    } catch (const std::bad_alloc&) {
                        refresh_failed(resource, *copy, E_OUTOFMEMORY);
                        return false;
                    }
                    continue;
                }
                if (copy->windowed_read) {
                    try {
                        std::array<unsigned char, read_page_bytes> stable;
                        const auto first = work.size();
                        constexpr UINT64 max_run = 8u << 20;
                        const auto stage_page = [&](UINT64 at, const auto& uploaded) {
                            const UINT64 size = (std::min)(read_page_bytes, copy->bytes - at);
                            if (!linear_detail::guarded_copy(stable.data(), source + at, static_cast<std::size_t>(size))) {
                                if (copy->private_read_mirror && x2w_local::first_calls(mirror_fault_logged_, 16))
                                    x2w_local::logf("x2w-d3d12 address SRV refresh read failed title=%p offset=%llu bytes=%llu gpu=0x%llx source_type=0x%lx",
                                                     static_cast<const void*>(source), at, size, resource->GetGPUVirtualAddress(),
                                                     static_cast<unsigned long>(copy->source_type));
                                refresh_failed(resource, *copy, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                                return false;
                            }
                            if (uploaded.size() == size && !std::memcmp(uploaded.data(), stable.data(), size)) return true;
                            if (work.size() != first && work.back().offset + work.back().bytes == at &&
                                work.back().bytes + size <= max_run) {
                                work.back().bytes += size;
                            } else {
                                work.push_back({resource, copy, source, at, size, nullptr,
                                                S_OK, false, false, true, false, 0, true});
                            }
                            return true;
                        };
                        if (copy->private_read_mirror) {
                            UINT64 next_page = 0;
                            const auto& selection = windows.at(resource);
                            if (selection.title != reinterpret_cast<UINT64>(copy->title)) return false;
                            for (const auto& [begin, end] : selection.ranges) {
                                if (begin >= end || end > copy->bytes) return false;
                                next_page = (std::max)(next_page, begin & ~(read_page_bytes - 1));
                                for (; next_page < end; next_page += read_page_bytes) {
                                    if (!stage_page(next_page, copy->read_pages.try_emplace(next_page).first->second))
                                        return false;
                                }
                            }
                        } else {
                            for (const auto& [at, uploaded] : copy->read_pages)
                                if (!stage_page(at, uploaded)) return false;
                        }
                        if (work.size() == first) copy->stale = false;
                    } catch (const std::bad_alloc&) {
                        refresh_failed(resource, *copy, E_OUTOFMEMORY);
                        return false;
                    }
                    continue;
                }
                if (copy->bound.empty() && x2w_local::probe_readable(reinterpret_cast<std::uintptr_t>(source), bytes) < bytes) {
                    if (x2w_local::first_calls(unreadable_logged_, 4))
                        x2w_local::logf("x2w-d3d12 linear buffer %p: title memory %p is no longer readable; its backing "
                                        "keeps the last upload", static_cast<void*>(resource), static_cast<const void*>(source));
                    ++totals_.unreadable;
                    if (record.info.adopted) return false;
                    continue;
                }
                // The first refresh copies the whole range: the backing's bytes are not known. After that,
                // compare 4 KiB blocks and copy contiguous changed runs. Runs with a gap of at most one
                // block are merged, so a scattered set of changed pages costs one copy per region rather
                // than one copy from the first to the last changed byte. For an adopted backing, cap
                // the staging reservations made before execute to a fraction of the pool. Very
                // fragmented changes fall back to a single span.
                const std::size_t work_before = work.size();
                try {
                    std::vector<std::pair<UINT64, UINT64>> runs;
                    const std::size_t max_runs = record.info.adopted ? (std::max)(std::size_t{1}, staging_limit() / 8) : 1024;
                    if (copy->uploaded.size() == bytes) {
                        constexpr UINT64 block = 4096;
                        std::array<unsigned char, block> stable;
                        for (UINT64 at = 0; at < bytes; at += block) {
                            const UINT64 size = (std::min)(block, bytes - at);
                            const unsigned char* old_bytes = copy->uploaded.data() + at;
                            const unsigned char* new_bytes = source + at;
                            if (record.info.adopted) {
                                if (!linear_detail::guarded_copy(stable.data(), new_bytes, static_cast<std::size_t>(size))) {
                                    refresh_failed(resource, *copy, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                                    return false;
                                }
                                new_bytes = stable.data();
                            }
                            if (std::memcmp(old_bytes, new_bytes, static_cast<std::size_t>(size)) == 0) continue;
                            if (copy->preserve_gpu_dwords) {
                                for (UINT64 word = 0; word < size; word += 4) {
                                    if (std::memcmp(old_bytes + word, new_bytes + word, 4) == 0) continue;
                                    const UINT64 offset = at + word;
                                    if (!runs.empty() && runs.back().second == offset) runs.back().second += 4;
                                    else runs.emplace_back(offset, offset + 4);
                                }
                                continue;
                            }
                            UINT64 first = 0, last = size;
                            while (first < size && old_bytes[first] == new_bytes[first]) ++first;
                            while (last > first && old_bytes[last - 1] == new_bytes[last - 1]) --last;
                            first = at + (first & ~UINT64{3});
                            last = (std::min)(bytes, at + ((last + 3) & ~UINT64{3}));
                            if (!runs.empty() && first - runs.back().second <= block) runs.back().second = last;
                            else runs.push_back({first, last});
                        }
                        if (runs.empty()) {
                            copy->stale = false;
                            continue;
                        }
                        if (!copy->preserve_gpu_dwords && runs.size() > max_runs)
                            runs = {{runs.front().first, runs.back().second}};
                    } else {
                        // After the first transfer, losing the CPU comparison
                        // baseline cannot authorize a full overwrite of GPU data.
                        if (copy->preserve_gpu_dwords && copy->whole_baseline_published) {
                            refresh_failed(resource, *copy, E_UNEXPECTED);
                            return false;
                        }
                        runs.push_back({0, bytes});
                    }
                    for (const auto& [offset, end] : runs) {
                        work.push_back({resource, copy, source, offset, end - offset, nullptr,
                                        S_OK, false, false, record.info.adopted != 0, copy->preserve_gpu_dwords});
                    }
                } catch (const std::bad_alloc&) {
                    work.resize(work_before);
                    refresh_failed(resource, *copy, E_OUTOFMEMORY);
                    if (record.info.adopted) return false;
                }
            }
        }
        // This submission's own refreshes, including those of a buffer the title released meanwhile.
        bool refused = false;
        const UINT64 own = work.empty() ? 0 : refresh(work, queue, &refused, on_write);
        if (refused) return false;

        // A GPU-only read or an unchanged CPU complement still needs earlier
        // producers to finish. The refresh queue normally supplies these waits.
        if (needs_copy_order && !own) {
            std::vector<std::pair<ID3D12Fence*, UINT64>> producers;
            ID3D12CommandQueue* blocker = nullptr;
            const char* why = nullptr;
            try {
                std::lock_guard lock(mutex_);
                if (!earlier_users(&producers, &blocker, &why)) return false;
            } catch (const std::bad_alloc&) { return false; }
            for (const auto& [fence, value] : producers)
                if (FAILED(queue->Wait(fence, value))) return false;
        }

        // Order this submission behind every refresh of a live copied buffer that may not have landed.
        UINT64 wait_for = own;
        {
            std::lock_guard lock(mutex_);
            for (auto& [resource, record] : records_)
                if (record.copy && record.copy->live && selected(resource, record) &&
                    record.copy->refresh_value > wait_for) wait_for = record.copy->refresh_value;
            const auto valid = [&](ID3D12Resource* resource) {
                const auto found = records_.find(resource);
                return found != records_.end() && found->second.copy && found->second.copy->live &&
                    !found->second.copy->gpu_written && !found->second.copy->stale;
            };
            for (auto* resource : material) if (!valid(resource)) return false;
            for (const auto& [resource, ranges] : windows) if (!valid(resource)) return false;
            if (proof && proof->possible_ && !proof->sources_.empty()) {
                proof->sealed_ = true;
                for (auto& source : proof->sources_) {
                    if (!gate_source_current(source) || source.failures != source.copy->refresh_failures) {
                        proof->unavailable_ = "source ledger changed during staging";
                        proof->sealed_ = false;
                        break;
                    }
                    source.refreshes = source.copy->refreshes;
                }
            }
            if (wait_for) {
                if (internal_fence_->GetCompletedValue() >= wait_for) {
                    ++totals_.consumer_ready;
                    wait_for = 0;
                } else if (!linear_detail::mutant("skip-consumer-wait")) {
                    ++totals_.consumer_waits;
                } else {
                    wait_for = 0;
                }
            }
        }
        if (wait_for) {
            const HRESULT hr = queue->Wait(internal_fence_, wait_for);
            if (FAILED(hr) && x2w_local::first_calls(wait_logged_, 4))
                x2w_local::logf("x2w-d3d12 linear buffers: queue %p could not wait for refresh 0x%llx (0x%08lx)",
                                static_cast<void*>(queue), static_cast<unsigned long long>(wait_for), static_cast<unsigned long>(hr));
            if (FAILED(hr) && (!material.empty() || !windows.empty())) return false;
        }
        return true;
    }

    // The selected CPU bytes already exist in the uploaded-byte ledgers. A gate owns the
    // mapping identities and ledger generations instead of retaining a second payload copy.
    [[nodiscard]] bool gate_snapshot_matches(const GateSnapshot& proof)
    {
        return check_gate_snapshot(proof) == GateSnapshotMatch::equal;
    }

private:
    enum class GateSnapshotMatch { equal, changed, invalid };

    GateSnapshotMatch check_gate_snapshot(const GateSnapshot& proof)
    {
        const auto fail = [&](const char* why, std::size_t span_count, UINT64 at,
                              GateSnapshotMatch status = GateSnapshotMatch::invalid) {
            static LONG reports;
            if (x2w_local::first_calls(reports, 16))
                x2w_local::logf("x2w-list-sync copied input proof failed: %s (sources=%zu spans=%zu offset=0x%llx)",
                                why, proof.sources_.size(), span_count, at);
            return status;
        };
        if (!proof.sealed_) return fail(proof.unavailable_, 0, 0);
        std::lock_guard lock(mutex_);
        for (const auto& source : proof.sources_) {
            const auto& copy = *source.copy;
            if (const char* why = gate_source_unavailable(source))
                return fail(why, source.spans.size(), source.spans.front().range.first);
            if (copy.refreshes != source.refreshes || copy.refresh_failures != source.failures)
                return fail("uploaded byte generation changed", source.spans.size(), source.spans.front().range.first);
            GateCompare compare{&source};
            if (!with_gate_source_mapping(proof, source, compare_gate_source, &compare))
                return fail("XMem mapping changed or became unreadable", source.spans.size(), source.spans.front().range.first);
            if (compare.why) return fail(compare.why, source.spans.size(), compare.offset, compare.status);
        }
        return GateSnapshotMatch::equal;
    }

public:
    // Caller holds the shared linear submission mutex and has observed this exact gate's
    // native arrival fence. The desktop queue is parked before the consumer. Earlier
    // work on it has finished; other queues must retire their latest users before copying.
    [[nodiscard]] GateRepair repair_gate_snapshot(GateSnapshot& proof, ID3D12CommandQueue* queue,
                                                  ID3D12Fence* gate, RefreshWrite on_write = nullptr) try
    {
        const auto report = [queue](GateRepair status, const char* why) {
            static LONG reports;
            if (x2w_local::first_calls(reports, 16))
                x2w_local::logf("x2w-list-sync copied input repair queue=%p %s", static_cast<void*>(queue), why);
            return status;
        };
        if (!proof.sealed_ || proof.sources_.size() != 1 || !gate)
            return report(GateRepair::failed, "requires one proven source and an active gate");
        auto& source = proof.sources_.front();
        const auto& copy = *source.copy;
        std::vector<GateRepairPage> pages;
        {
            std::lock_guard lock(mutex_);
            if (const char* why = repair_source_unavailable(source)) return report(GateRepair::failed, why);
            const auto order = gate_repair_order(queue, gate);
            if (order == GateRepair::retry) return report(order, "waiting for earlier access on another queue");
            if (order == GateRepair::failed) return report(order, "could not prove the gate's queue order");
            pages.reserve(max_gate_repair_pages);
            GateRepairCapture capture{&source, &pages};
            if (!with_gate_source_mapping(proof, source, capture_gate_repair, &capture) || !capture.valid)
                return report(GateRepair::failed, "could not freeze the changed pages in their original mapping");
        }
        if (pages.empty()) return GateRepair::complete;

        std::vector<RefreshWork> work;
        work.reserve(pages.size());
        for (const auto& page : pages) {
            auto& item = work.emplace_back(RefreshWork{source.resource, source.copy, copy.title, page.offset, page.bytes});
            item.material = true;
            item.packed = true;
            item.windowed_read = copy.windowed_read;
            item.frozen = page.data.data();
        }
        bool refused = false;
        const auto value = refresh(work, queue, &refused, on_write, gate, &source);
        if (refused || !value) return report(GateRepair::failed, "could not enqueue a fenced partial copy");

        // The consumer already waits on its private gate. Its queue cannot wait for
        // a later fence value, so observe the internal COPY fence here before release.
        constexpr ULONGLONG max_wait_ms = 100;
        const auto start = GetTickCount64();
        for (;;) {
            const auto done = internal_fence_->GetCompletedValue();
            if (done == UINT64_MAX) return report(GateRepair::failed, "lost the device before the copy completed");
            if (done >= value) break;
            if (GetTickCount64() - start >= max_wait_ms)
                return report(GateRepair::failed, "timed out before the copy completed");
            Sleep(1);
        }
        {
            std::lock_guard lock(mutex_);
            if (!gate_source_current(source) || copy.refresh_failures != source.failures ||
                copy.published_value != value || copy.refreshes != source.refreshes + pages.size())
                return report(GateRepair::failed, "could not verify the completed copy generation");
            source.refreshes = copy.refreshes;
        }
        const auto verified = check_gate_snapshot(proof);
        if (verified == GateSnapshotMatch::changed) return GateRepair::source_changed;
        if (verified != GateSnapshotMatch::equal) return GateRepair::failed;
        static LONG repaired;
        if (x2w_local::first_calls(repaired, 16))
            x2w_local::logf("x2w-list-sync copied input repair finished queue=%p pages=%zu first_offset=0x%llx fence=0x%llx",
                            static_cast<void*>(queue), pages.size(), pages.front().offset, value);
        return GateRepair::complete;
    } catch (const std::bad_alloc&) { return GateRepair::failed; }

    // After the title's lists were executed on `queue` (a queue wrapper): signals that queue's user fence,
    // so a later refresh can be ordered behind this submission (the producer wait). Nothing before the
    // first copied placement: earlier submissions cannot name a copied backing that did not exist yet.
    // Not called for a refused submission: its lists did not run, so no user value stands for them. The
    // caller holds the queue's order lock from its ExecuteCommandLists through this call.
    void after_submit(ID3D12CommandQueue* queue)
    {
        std::lock_guard lock(mutex_);
        if (!internal_queue_) return;
        UserQueue* user = user_queue(queue);
        if (!user) return;
        if (!user->fence && !user->untracked) {
            ID3D12Device* device = nullptr;
            HRESULT hr = queue->GetDevice(IID_PPV_ARGS(&device));
            if (SUCCEEDED(hr)) {
                hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&user->fence));
                device->Release();
            }
            if (FAILED(hr)) {
                user->fence = nullptr;
                x2w_local::logf("x2w-d3d12 linear buffers: queue %p has no user fence (0x%08lx); refreshes cannot wait for "
                                "its submissions", static_cast<void*>(queue), static_cast<unsigned long>(hr));
            }
        }
        if (!user->fence || FAILED(queue->Signal(user->fence, user->value + 1))) {
            // This submission cannot be waited for: a refresh that would have to wait for it is refused until
            // the queue's next submission has a value (which then covers this one).
            user->untracked = true;
            return;
        }
        user->untracked = false;
        ++user->value;
    }

    // The title enqueued Wait(fence, value) on `queue` (queue slot 17, already forwarded). Recorded until the
    // fence reaches the value: a refresh that would have to wait for a submission behind it is refused (see
    // the producer wait). The caller holds the queue's order lock from the desktop Wait through this call.
    void note_title_wait(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value)
    {
        pause_at(pause_title_wait);
        note_wait(queue, fence, value, false);
    }

    void note_runtime_gate(ID3D12CommandQueue* queue, ID3D12Fence* fence)
    {
        note_wait(queue, fence, 1, true);
    }

    // List-memory write markers can publish title bytes on the worker after the native
    // submission call returned. Give earlier same-queue markers a chance to publish
    // before taking a CPU snapshot. An unresolved gate may need future title work, so the
    // wait is bounded and never changes the producer checks for the actual GPU copy.
    [[nodiscard]] bool await_snapshot_gates(ID3D12CommandQueue* queue, ULONGLONG max_wait_ms = 16)
    {
        const auto start = GetTickCount64();
        for (;;) {
            {
                std::lock_guard lock(mutex_);
                const auto found = std::find_if(users_.begin(), users_.end(), [queue](const auto& user) {
                    return user.queue == queue;
                });
                if (found == users_.end()) return true;
                auto& user = *found;
                prune_waits(user);
                if (user.lost_wait_before) return false;
                const auto pending_gate = std::find_if(user.waits.begin(), user.waits.end(), [](const auto& wait) {
                    return wait.runtime_gate;
                });
                if (pending_gate == user.waits.end()) return true;
                if (std::any_of(user.waits.begin(), user.waits.end(), [&](const auto& wait) {
                        return !wait.runtime_gate && wait.before <= pending_gate->before;
                    })) return false;
            }
            if (GetTickCount64() - start >= max_wait_ms) return false;
            Sleep(1);
        }
    }

    // A queue's order lock, held until destroyed or release() (an empty one holds nothing).
    class QueueOrder {
    public:
        QueueOrder() = default;
        explicit QueueOrder(SRWLOCK* lock) : lock_(lock)
        {
            if (lock_) AcquireSRWLockExclusive(lock_);
        }
        QueueOrder(QueueOrder&& other) noexcept : lock_(other.lock_) { other.lock_ = nullptr; }
        QueueOrder(const QueueOrder&) = delete;
        QueueOrder& operator=(const QueueOrder&) = delete;
        QueueOrder& operator=(QueueOrder&&) = delete;
        ~QueueOrder() { release(); }
        void release()
        {
            if (lock_) ReleaseSRWLockExclusive(lock_);
            lock_ = nullptr;
        }

    private:
        SRWLOCK* lock_ = nullptr;
    };

    // Takes the order lock of `queue` (see the order lock above): queue slot 17 (title_wait) across the
    // desktop Wait and note_title_wait, a queue wrapper's submission across the title's ExecuteCommandLists
    // and after_submit. The caller holds none of this file's locks, nor draw_lock or allocator_lock. A queue
    // whose record cannot be stored shares one fallback lock.
    [[nodiscard]] QueueOrder queue_order(ID3D12CommandQueue* queue, bool title_wait)
    {
        // Mutant: slot 17 takes no lock, so a submission on another thread can take its user value between
        // the desktop Wait and its record.
        if (title_wait && linear_detail::mutant("unlocked-title-wait")) return QueueOrder{};
        SRWLOCK* lock = &order_fallback_;
        {
            std::lock_guard guard(mutex_);
            if (UserQueue* user = user_queue(queue)) lock = &user->order;
        }
        return QueueOrder(lock);
    }

    // Fixtures only (x2w_d3d12_linear_buffer_test_pause): the next refresh that reaches `point` sets
    // `reached`, then waits up to 20 s for `resume`, holding no lock. One shot per arming. The points:
    // before its staging (after the snapshot), after the title bytes are staged (before its copy is
    // executed), and after the copy is executed and signalled (before it is published). The last point
    // parks the next title Wait (queue slot 17) after the desktop Wait and before note_title_wait records
    // it, holding that queue's order lock (and nothing else). Null events disarm the point, so a fixture can
    // close its events when nothing came.
    enum PausePoint : unsigned { pause_before_stage, pause_after_stage, pause_after_execute, pause_title_wait, pause_points };
    bool arm_pause(unsigned point, HANDLE reached, HANDLE resume)
    {
        if (point >= pause_points) return false;
        std::lock_guard lock(pause_mutex_);
        pauses_[point] = reached && resume ? Pause{reached, resume} : Pause{};
        if (pauses_[point].reached) pauses_armed_.store(true);
        return true;
    }

    // The internal queue, AddRef'd, for fixtures that hold refreshes in flight; null before the first
    // copied placement.
    ID3D12CommandQueue* internal_queue()
    {
        std::lock_guard lock(mutex_);
        if (internal_queue_) internal_queue_->AddRef();
        return internal_queue_;
    }

    bool info(ID3D12Resource* resource, X2wLinearBufferInfo* out)
    {
        std::lock_guard lock(mutex_);
        const auto found = records_.find(resource);
        if (found == records_.end()) return false;
        *out = found->second.info;
        if (const Copied* copy = found->second.copy.get()) {
            out->refreshes = copy->refreshes;
            out->bytes_copied = copy->bytes_copied;
            out->last_staging = copy->last_staging;
            out->last_fence = copy->refresh_value;
            out->stale = copy->stale ? 1 : 0;
            out->gpu_written = copy->gpu_written ? 1 : 0;
            out->refresh_failures = copy->refresh_failures;
            out->last_refresh_hr = copy->last_refresh_hr;
            out->adopted = found->second.info.adopted;
        }
        return true;
    }

    void totals(X2wLinearBufferTotals* out)
    {
        std::lock_guard lock(mutex_);
        *out = totals_;
    }

private:
    static constexpr UINT64 read_page_bytes = 4096;
    template<class F>
    static bool visit_unwritten(const std::vector<ReadWindow>& ranges, UINT64 begin, UINT64 end, F emit)
    {
        auto next = std::lower_bound(ranges.begin(), ranges.end(), begin,
            [](const ReadWindow& range, UINT64 at) { return range.second <= at; });
        for (; next != ranges.end() && next->first < end; ++next) {
            if (begin < next->first && !emit(begin, next->first)) return false;
            begin = next->second;
            if (begin >= end) return true;
        }
        return begin >= end || emit(begin, end);
    }
    struct Copied {
        const unsigned char* title = nullptr;
        UINT64 bytes = 0;
        bool live = true;
        std::vector<unsigned char> uploaded;  // last CPU bytes copied to the backing, excluding subsequent GPU stores
        std::vector<unsigned char> bound;     // skip-refresh mutant: the bytes at placement
        std::map<UINT64, std::vector<unsigned char>> read_pages; // baseline per referenced page
        std::vector<ReadWindow> gpu_copy_ranges; // exact submitted GPU copy destinations
        std::map<ReadWindow, std::vector<unsigned char>> cpu_spans; // baselines between GPU destinations
        bool windowed_read = false;
        bool private_read_mirror = false;
        DWORD source_type = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> mirror;
        UINT64 refreshes = 0, bytes_copied = 0, last_staging = 0, refresh_failures = 0;
        UINT64 refresh_value = 0;  // internal fence value of the last enqueued refresh
        UINT64 published_value = 0;  // internal fence value of the newest refresh published into `uploaded`
        bool stale = false;
        bool gpu_written = false;  // a recorded copy wrote it: not refreshed any more
        bool preserve_gpu_dwords = false;
        bool whole_baseline_published = false;
        HRESULT last_refresh_hr = S_OK;
    };
    struct RefreshWork {
        ID3D12Resource* dest;
        std::shared_ptr<Copied> copy;
        const unsigned char* source;
        UINT64 offset, bytes;
        Staging* staging = nullptr;
        HRESULT hr = S_OK;
        bool unreadable = false;
        bool faulted = false;
        bool material = false;
        bool packed = false;
        UINT64 staging_offset = 0;
        bool windowed_read = false;
        bool exact_read = false;
        const unsigned char* frozen = nullptr;
    };
    static ULONG_PTR writable_copy_address(const Copied& copy, UINT64 offset, UINT64 bytes)
    {
        if (!copy.live || copy.gpu_written || !copy.preserve_gpu_dwords || !bytes ||
            offset > copy.bytes || bytes > copy.bytes - offset) return 0;
        const auto address = reinterpret_cast<ULONG_PTR>(copy.title + offset);
        return (address % 4 || bytes % 4) ? 0 : address;
    }
    static bool merge_gpu_words(unsigned char* title, unsigned char* uploaded, const unsigned char* before,
                                const unsigned char* after, std::size_t bytes) noexcept
    {
        __try {
            for (std::size_t block = 0; block < bytes;) {
                const auto length = (std::min)(std::size_t{4096}, bytes - block);
                if (std::memcmp(before + block, after + block, length)) {
                    for (std::size_t i = block; i < block + length; i += sizeof(LONG)) {
                        LONG old_word, new_word;
                        std::memcpy(&old_word, before + i, sizeof(old_word));
                        std::memcpy(&new_word, after + i, sizeof(new_word));
                        if (old_word != new_word &&
                            InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(title + i), new_word, old_word) == old_word &&
                            uploaded)
                            std::memcpy(uploaded + i, &new_word, sizeof(new_word));
                    }
                }
                block += length;
            }
        } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                    GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            return false;
        }
        return true;
    }
    static void add_read_window(Copied& copy, UINT64 offset, UINT64 bytes)
    {
        for (UINT64 at = offset & ~(read_page_bytes - 1); at < offset + bytes; at += read_page_bytes)
            copy.read_pages.try_emplace(at);
    }
    struct Record {
        X2wLinearBufferInfo info{};
        std::shared_ptr<Copied> copy;  // shared: a submission's snapshot outlives a discard
    };
    static bool submit_selects_copy(ID3D12Resource* resource, const Record& record,
                                    const std::unordered_set<ID3D12Resource*>& material, const ReadWindows& windows)
    {
        if (record.copy && record.copy->private_read_mirror) return windows.count(resource) != 0;
        return !record.info.adopted || linear_buffer_mode() != LinearBufferMode::off || material.count(resource) != 0;
    }

    static bool submit_reads_cpu(ID3D12Resource* resource, const Copied& copy, const ReadWindows& windows)
    {
        const auto has_cpu_range = [&](UINT64 start, UINT64 end) {
            return !visit_unwritten(copy.gpu_copy_ranges, start, end, [](UINT64, UINT64) { return false; });
        };
        if (!copy.windowed_read) return has_cpu_range(0, copy.bytes);
        if (copy.private_read_mirror && copy.gpu_copy_ranges.empty()) return !windows.at(resource).ranges.empty();
        for (const auto& [page, baseline] : copy.read_pages)
            if (page < copy.bytes && has_cpu_range(page, page + (std::min)(read_page_bytes, copy.bytes - page))) return true;
        return false;
    }

    // mutex_ is held so that the ranges are the same ranges used by before_submit.
    bool remember_gate_source(GateSnapshot& proof, ID3D12Resource* resource, const std::shared_ptr<Copied>& copy,
                              const ReadWindows& windows)
    {
        constexpr UINT64 max_source_bytes = 256u << 20;
        proof.unavailable_ = "source budget or immutable ledger unavailable";
        if (!copy->bound.empty() || copy->bytes > max_source_bytes - proof.recorded_bytes_) return false;
        GateSnapshot::Source source{};
        source.resource = resource;
        source.copy = copy;
        source.failures = copy->refresh_failures;
        source.gpu_ranges = copy->gpu_copy_ranges;
        source.windowed = copy->windowed_read;
        using Baseline = GateSnapshot::Baseline;
        const auto add = [&](UINT64 begin, UINT64 end, Baseline kind) {
            source.spans.push_back({{begin, end}, kind});
        };
        const auto page = [&](UINT64 begin) {
            const UINT64 end = begin + (std::min)(read_page_bytes, copy->bytes - begin);
            if (source.gpu_ranges.empty()) add(begin, end, Baseline::page);
            else visit_unwritten(source.gpu_ranges, begin, end, [&](UINT64 from, UINT64 to) {
                add(from, to, Baseline::complement);
                return true;
            });
        };
        if (!copy->windowed_read && source.gpu_ranges.empty()) {
            add(0, copy->bytes, Baseline::whole);
        } else if (!copy->windowed_read) {
            for (UINT64 at = 0; at < copy->bytes; at += read_page_bytes) page(at);
        } else if (copy->private_read_mirror && source.gpu_ranges.empty()) {
            const auto& selection = windows.at(resource);
            source.lease = selection.lease;
            UINT64 next_page = 0;
            for (const auto& [begin, end] : selection.ranges) {
                if (begin >= end || end > copy->bytes) return false;
                next_page = (std::max)(next_page, begin & ~(read_page_bytes - 1));
                for (; next_page < end; next_page += read_page_bytes) page(next_page);
            }
        } else {
            for (const auto& [at, baseline] : copy->read_pages) page(at);
        }
        if (source.spans.empty()) return false;
        proof.unavailable_ = "source has no stable XMem mapping identity";
        if (source.lease) {
            if (!source.lease->pin.matches(source.lease->guest_page)) return false;
        } else {
            static std::atomic<X2WXMemWritebackScope> cached{};
            auto scope = cached.load();
            if (!scope) {
                HMODULE module = nullptr;
                if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"xmem.dll", &module)) return false;
                scope = reinterpret_cast<X2WXMemWritebackScope>(GetProcAddress(module, "x2w_xmem_writeback_scope"));
                if (!scope) return false;
                cached.store(scope);
            }
            proof.scope_ = scope;
            const auto address = reinterpret_cast<ULONG_PTR>(copy->title) + source.spans.front().range.first;
            const auto bytes = source.spans.back().range.second - source.spans.front().range.first;
            const auto first = address / x2w_xmem_writeback_page_bytes;
            const auto last = (address + bytes - 1) / x2w_xmem_writeback_page_bytes;
            source.physical.resize(last - first + 1);
            if (!scope(address, bytes, source.physical.data(), source.physical.size(), nullptr, nullptr) ||
                std::find(source.physical.begin(), source.physical.end(), 0) != source.physical.end()) return false;
        }
        proof.recorded_bytes_ += copy->bytes;
        proof.sources_.push_back(std::move(source));
        return true;
    }

    const char* gate_source_unavailable(const GateSnapshot::Source& source)
    {
        const auto found = records_.find(source.resource);
        const auto& copy = *source.copy;
        if (found == records_.end() || found->second.copy != source.copy || !copy.live) return "CPU backing was replaced or retired";
        if (copy.stale) return "CPU upload is stale";
        if (copy.gpu_written || copy.gpu_copy_ranges != source.gpu_ranges) return "GPU write coverage changed";
        if (copy.windowed_read != source.windowed) return "CPU backing changed its upload scope";
        // Recordings can add new windows while this gate waits. Compare or capture each original
        // span against its own published bytes; expanding the page map leaves those entries intact.
        return nullptr;
    }

    bool gate_source_current(const GateSnapshot::Source& source)
    {
        return gate_source_unavailable(source) == nullptr;
    }

    static bool with_gate_source_mapping(const GateSnapshot& proof, const GateSnapshot::Source& source,
                                         void (*apply)(void*), void* context)
    {
        if (source.lease) {
            if (!source.lease->pin.matches(source.lease->guest_page)) return false;
            apply(context);
            return source.lease->pin.matches(source.lease->guest_page);
        }
        const auto address = reinterpret_cast<ULONG_PTR>(source.copy->title) + source.spans.front().range.first;
        const auto bytes = source.spans.back().range.second - source.spans.front().range.first;
        // The XMem callback only reads the identity array during validation.
        return proof.scope_(address, bytes, const_cast<ULONG64*>(source.physical.data()), source.physical.size(), apply, context);
    }

    const char* repair_source_unavailable(const GateSnapshot::Source& source)
    {
        const auto& copy = *source.copy;
        if (const char* why = gate_source_unavailable(source)) return why;
        if (!source.gpu_ranges.empty() || copy.preserve_gpu_dwords) return "CPU backing also preserves GPU-written bytes";
        if (copy.refreshes != source.refreshes || copy.refresh_failures != source.failures) return "uploaded byte generation changed";
        return nullptr;
    }

    static constexpr std::size_t max_gate_repair_pages = 64;
    struct GateRepairPage {
        UINT64 offset = 0;
        UINT64 bytes = 0;
        std::array<unsigned char, read_page_bytes> data{};
    };
    struct GateRepairCapture {
        const GateSnapshot::Source* source;
        std::vector<GateRepairPage>* pages;
        bool valid = false;
    };

    static void capture_gate_repair(void* context)
    {
        auto& capture = *static_cast<GateRepairCapture*>(context);
        const auto& copy = *capture.source->copy;
        auto& changed = *capture.pages;
        GateRepairPage page;
        for (const auto& span : capture.source->spans) {
            const auto [begin, end] = span.range;
            const auto* baseline = &copy.uploaded;
            if (span.baseline == GateSnapshot::Baseline::page) {
                const auto found = copy.read_pages.find(begin);
                if (found == copy.read_pages.end()) return;
                baseline = &found->second;
            } else if (span.baseline != GateSnapshot::Baseline::whole) {
                return;
            }
            if (baseline->size() != end - begin) return;
            for (UINT64 at = begin; at < end; at += page.bytes) {
                page.offset = at;
                page.bytes = (std::min)(read_page_bytes, end - at);
                if (!linear_detail::guarded_copy(page.data.data(), copy.title + at, page.bytes)) return;
                if (std::memcmp(baseline->data() + (at - begin), page.data.data(), page.bytes) == 0) continue;
                if (changed.size() == max_gate_repair_pages) return;
                changed.push_back(page);
            }
        }
        capture.valid = true;
    }

    struct GateCompare {
        const GateSnapshot::Source* source;
        const char* why = "incomplete CPU byte ledger";
        UINT64 offset = 0;
        GateSnapshotMatch status = GateSnapshotMatch::invalid;
    };

    static GateSnapshotMatch compare_cpu_span(const unsigned char* left, const unsigned char* right, std::size_t bytes) noexcept
    {
        __try {
            return std::memcmp(left, right, bytes) == 0 ? GateSnapshotMatch::equal : GateSnapshotMatch::changed;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return GateSnapshotMatch::invalid; }
    }

    static void compare_gate_source(void* context)
    {
        auto& compare = *static_cast<GateCompare*>(context);
        const auto& source = *compare.source;
        const auto& copy = *source.copy;
        using Baseline = GateSnapshot::Baseline;
        for (const auto& span : source.spans) {
            const auto [begin, end] = span.range;
            compare.offset = begin;
            const std::vector<unsigned char>* baseline = &copy.uploaded;
            if (span.baseline == Baseline::page) {
                const auto found = copy.read_pages.find(begin);
                if (found == copy.read_pages.end()) return;
                baseline = &found->second;
            } else if (span.baseline == Baseline::complement) {
                const auto found = copy.cpu_spans.find(span.range);
                if (found == copy.cpu_spans.end()) return;
                baseline = &found->second;
            }
            if (baseline->size() != end - begin) return;
            const auto result = compare_cpu_span(copy.title + begin, baseline->data(), baseline->size());
            if (result != GateSnapshotMatch::equal) {
                compare.status = result;
                compare.why = result == GateSnapshotMatch::changed ? "CPU source bytes changed" : "CPU source became unreadable";
                return;
            }
        }
        compare.why = nullptr;
    }
    struct Staging {
        ID3D12Resource* buffer = nullptr;
        unsigned char* mapped = nullptr;
        UINT64 bytes = 0, id = 0;
        linear_detail::StagingUse use;  // protected by mutex_

        ~Staging()
        {
            if (mapped) buffer->Unmap(0, nullptr);
            if (buffer) buffer->Release();
        }
    };
    struct RefreshList {
        ID3D12CommandAllocator* allocator = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        UINT64 value = 0;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mirrors;
    };
    // A title Wait or runtime list-memory gate still pending; `before` is the first user
    // value it precedes.
    struct QueueWait {
        ID3D12Fence* fence;
        UINT64 value, before;
        bool runtime_gate;
    };
    // A queue wrapper's desktop queue, its user fence (signalled after each submission of the title's
    // lists), the title waits it may still sit behind and its order lock (queue_order). Kept for the
    // process, as the queues are, at a stable address (users_ is a deque that only grows).
    struct UserQueue {
        SRWLOCK order = SRWLOCK_INIT;
        ID3D12CommandQueue* queue = nullptr;
        ID3D12Fence* fence = nullptr;
        UINT64 value = 0;        // the latest submission's user fence value (0: none yet)
        bool untracked = false;  // the latest submission has no fence value: it cannot be waited for
        std::vector<QueueWait> waits;
        UINT64 lost_wait_before = 0;  // a title wait that could not be stored precedes this user value (0: none)
    };
    struct Heap {
        void* base;
        ID3D12Heap* heap;
        UINT64 generation, bytes;
        x2w_budget::Ticket* budget;  // the heap's budget ticket (X2W_D3D12_BUDGET), counted while a buffer uses it
    };
    // 2048 staging buffers (one per changed run); X2W_TEST_LINEAR_STAGING_LIMIT=<n> (fixtures) lowers it,
    // to make the pool fill.
    static std::size_t staging_limit()
    {
        static const std::size_t limit = [] {
            const DWORD saved = GetLastError();
            char value[16]{};
            const DWORD n = GetEnvironmentVariableA("X2W_TEST_LINEAR_STAGING_LIMIT", value, sizeof(value));
            SetLastError(saved);
            const unsigned long parsed = n && n < sizeof(value) ? std::strtoul(value, nullptr, 10) : 0;
            return parsed ? static_cast<std::size_t>(parsed) : std::size_t{2048};
        }();
        return limit;
    }

    // A fixture's pause (arm_pause); nothing unless one was armed.
    void pause_at(unsigned point)
    {
        if (!pauses_armed_.load()) return;
        Pause pause{};
        {
            std::lock_guard lock(pause_mutex_);
            pause = pauses_[point];
            pauses_[point] = {};
        }
        if (!pause.reached) return;
        SetEvent(pause.reached);
        WaitForSingleObject(pause.resume, 20000);
    }

    // Under mutex_. The record of `queue`, created on first use; null if it cannot be stored.
    UserQueue* user_queue(ID3D12CommandQueue* queue)
    {
        for (UserQueue& user : users_)
            if (user.queue == queue) return &user;
        try {
            users_.emplace_back();
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
        users_.back().queue = queue;
        return &users_.back();
    }
    void note_wait(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, bool runtime_gate)
    {
        if (!fence || fence->GetCompletedValue() >= value) return;
        std::lock_guard lock(mutex_);
        UserQueue* user = user_queue(queue);
        if (!user) return;
        prune_waits(*user);
        try {
            user->waits.push_back({fence, value, user->value + 1, runtime_gate});
            fence->AddRef();
        } catch (const std::bad_alloc&) {
            // Future refreshes cannot order against the lost wait until a later user fence passes it.
            if (!user->lost_wait_before) user->lost_wait_before = user->value + 1;
        }
    }
    // Under mutex_: forgets the title waits whose fences reached their values, and a lost one once the first
    // submission behind it completed.
    static void prune_waits(UserQueue& user)
    {
        if (user.lost_wait_before && user.fence && user.value >= user.lost_wait_before &&
            user.fence->GetCompletedValue() >= user.lost_wait_before)
            user.lost_wait_before = 0;
        auto& waits = user.waits;
        for (std::size_t i = 0; i < waits.size();) {
            if (waits[i].fence->GetCompletedValue() >= waits[i].value) {
                waits[i].fence->Release();
                waits[i] = waits.back();
                waits.pop_back();
            } else {
                ++i;
            }
        }
    }

    // Only the arrived queue can be omitted. Do not add a dependency on any
    // other queue; it may already be waiting for the gate's consumer.
    GateRepair gate_repair_order(ID3D12CommandQueue* queue, ID3D12Fence* gate)
    {
        const auto gate_done = gate->GetCompletedValue();
        if (gate_done != 0) return GateRepair::failed;
        bool found = false;
        bool foreign_pending = false;
        for (auto& user : users_) {
            if (user.untracked) return GateRepair::failed;
            const auto done = user.fence ? user.fence->GetCompletedValue() : 0;
            if (done == UINT64_MAX) return GateRepair::failed;
            if (user.queue == queue) {
                if (user.lost_wait_before || !user.fence || done >= user.value) return GateRepair::failed;
                found = std::any_of(user.waits.begin(), user.waits.end(), [&](const auto& wait) {
                    return wait.runtime_gate && wait.fence == gate && wait.value == 1 && wait.before <= user.value;
                });
            } else if (done < user.value) {
                foreign_pending = true;
            }
        }
        if (!found) return GateRepair::failed;
        return foreign_pending ? GateRepair::retry : GateRepair::complete;
    }
    // Under mutex_: the (user fence, value) of each queue's latest submission that has not completed, which
    // a refresh's copy waits for, in *out. False when one of them has no safe completion order (behind an
    // unreached title wait, or without a fence value): the refresh must not be enqueued and the submission is
    // refused (see the producer wait above); *blocker and *why name the first such queue. bad_alloc
    // propagates: a refresh that cannot list what it waits for is not enqueued either.
    bool earlier_users(std::vector<std::pair<ID3D12Fence*, UINT64>>* out, ID3D12CommandQueue** blocker, const char** why)
    {
        bool safe = true;
        for (UserQueue& user : users_) {
            prune_waits(user);
            const bool pending = user.fence && user.value && user.fence->GetCompletedValue() < user.value;
            if (!pending && !user.untracked) continue;
            const char* reason = user.untracked ? "its latest submission has no user fence value" : nullptr;
            if (!reason && user.lost_wait_before && user.lost_wait_before <= user.value)
                reason = "its latest submission is behind a title Wait that could not be recorded";
            for (const QueueWait& wait : user.waits)
                if (!reason && wait.before <= user.value)
                    reason = wait.runtime_gate ? "its latest submission is behind a pending list-memory gate" :
                                                 "its latest submission is behind a title Wait that has not completed";
            if (reason) {
                // Mutant: the blocked queue is not waited for and the refresh goes ahead (it may overlap that read).
                if (linear_detail::mutant("accept-unsafe-refresh")) continue;
                if (safe) {
                    *blocker = user.queue;
                    *why = reason;
                }
                safe = false;
                continue;
            }
            if (linear_detail::mutant("skip-producer-wait")) continue;
            out->emplace_back(user.fence, user.value);
        }
        return safe;
    }

    HRESULT feature(ID3D12Device* device)
    {
        if (feature_device_ != device) {
            feature_device_ = device;
            ++totals_.feature_queries;
            D3D12_FEATURE_DATA_EXISTING_HEAPS heaps{};
            const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &heaps, sizeof(heaps));
            feature_hr_ = FAILED(hr) ? hr
                        : heaps.Supported && !linear_detail::existing_heaps_forced_off() ? S_OK : DXGI_ERROR_UNSUPPORTED;
            x2w_local::logf("x2w-d3d12 linear buffers (X2W_D3D12_LINEAR_BUFFERS=%s): D3D12_FEATURE_EXISTING_HEAPS -> 0x%08lx "
                            "supported=%d%s", linear_buffer_mode() == LinearBufferMode::copy ? "copy" : "1",
                            static_cast<unsigned long>(hr), heaps.Supported ? 1 : 0,
                            linear_detail::existing_heaps_forced_off() ? " (reported as unsupported: X2W_TEST_EXISTING_HEAPS_UNSUPPORTED)" : "");
        }
        return feature_hr_;
    }

    // A private range only (place() decides the rest). Its heap is opened once per allocation base and
    // cached: the open heap keeps the range from being released, so the base cannot name other memory.
    HRESULT share(ID3D12Device* device, const PlacedBufferRange& range, UINT64 offset, UINT64 width, bool uav,
                  ID3D12Resource** out, UINT64* generation, x2w_budget::Ticket** budget)
    {
        const Heap* entry = nullptr;
        for (const Heap& known : heaps_)
            if (known.base == range.base) entry = &known;
        if (entry) {
            ++totals_.heap_cache_hits;
        } else {
            ID3D12Device3* device3 = nullptr;
            ID3D12Heap* heap = nullptr;
            HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device3));
            if (SUCCEEDED(hr)) {
                x2w_local::commit_lazy_block(range.base);
                ++totals_.heap_opens;
                hr = device3->OpenExistingHeapFromAddress(range.base, IID_PPV_ARGS(&heap));
                device3->Release();
                if (FAILED(hr)) ++totals_.heap_open_failures;
            }
            if (FAILED(hr)) return hr;
            try {
                heaps_.push_back({range.base, heap, ++generation_, heap->GetDesc().SizeInBytes, x2w_budget::backing_heap(heap, 0)});
            } catch (const std::bad_alloc&) {
                heap->Release();
                return E_OUTOFMEMORY;
            }
            entry = &heaps_.back();
        }
        *generation = entry->generation;
        *budget = entry->budget;
        if (entry->bytes < offset || width > entry->bytes - offset) return E_INVALIDARG;
        const auto desc = linear_detail::buffer(width, static_cast<D3D12_RESOURCE_FLAGS>(
            (uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE) | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER));
        const HRESULT hr = device->CreatePlacedResource(entry->heap, offset, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(out));
        if (FAILED(hr)) ++totals_.place_failures;
        return hr;
    }

    // The internal refresh queue and its fence, created once (under mutex_, from place()).
    HRESULT internal_ready(ID3D12Device* device)
    {
        if (internal_queue_) return S_OK;
        if (internal_tried_) return internal_hr_;
        internal_tried_ = true;
        const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_COPY};
        ID3D12CommandQueue* queue = nullptr;
        ID3D12Fence* fence = nullptr;
        internal_hr_ = device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue));
        if (SUCCEEDED(internal_hr_)) internal_hr_ = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (FAILED(internal_hr_)) {
            if (queue) queue->Release();
            x2w_local::logf("x2w-d3d12 linear buffers: the internal refresh queue could not be created (0x%08lx); copied "
                            "buffers keep the default backing", static_cast<unsigned long>(internal_hr_));
            return internal_hr_;
        }
        queue->SetName(L"x2w linear-buffer refresh");
        internal_device_ = device;
        internal_queue_ = queue;
        internal_fence_ = fence;
        return S_OK;
    }

    // Staging, the refresh list and the internal queue, without mutex_; then publish under it.
    // Returns the internal fence value of the refresh it enqueued (0: none). *refused: the refresh had no
    // safe completion order and nothing was enqueued or published (the submission on `queue` is refused).
    template <class Work>
    UINT64 refresh(std::vector<Work>& work, ID3D12CommandQueue* queue, bool* refused, RefreshWrite on_write,
                   ID3D12Fence* repair_gate = nullptr, const GateSnapshot::Source* repair_source = nullptr)
    {
        pause_at(pause_before_stage);
        std::vector<Staging*> taken;
        try {
            taken.reserve((std::min)(work.size(), staging_limit()));
        } catch (const std::bad_alloc&) {
            std::lock_guard lock(mutex_);
            for (Work& w : work) refresh_failed(w.dest, *w.copy, E_OUTOFMEMORY);
            *refused = std::any_of(work.begin(), work.end(), [](const auto& w) { return w.material; });
            return 0;
        }
        bool any_staged = false;
        for (std::size_t first = 0; first < work.size();) {
            std::size_t end = first + 1;
            UINT64 packed_bytes = work[first].bytes;
            // Work for each destination is contiguous and its ranges are
            // disjoint. Pack the changed words, keeping their copy destinations.
            if (work[first].windowed_read) {
                constexpr UINT64 max_packed = 8u << 20;
                while (end < work.size() && work[end].windowed_read && work[end].bytes <= max_packed - packed_bytes) {
                    work[end].staging_offset = packed_bytes;
                    packed_bytes += work[end].bytes;
                    ++end;
                }
            } else if (work[first].packed) {
                while (end < work.size() && work[end].dest == work[first].dest) {
                    work[end].staging_offset = packed_bytes;
                    packed_bytes += work[end].bytes;
                    ++end;
                }
            }
            Staging* staging = nullptr;
            const HRESULT hr = acquire_staging(packed_bytes, taken, &staging, !repair_gate);
            if (SUCCEEDED(hr)) taken.push_back(staging);
            for (; first < end; ++first) {
                Work& w = work[first];
                w.hr = hr;
                if (FAILED(hr)) continue;
                w.staging = staging;
                // The title can release or remap the source after the first
                // memory probe. Check it again at the guarded read.
                const unsigned char* from = w.frozen ? w.frozen : w.source + w.offset;
                const auto bytes = static_cast<std::size_t>(w.bytes);
                if (!w.frozen && !w.packed && !linear_detail::mutant("copy-after-retire") &&
                    x2w_local::probe_readable(reinterpret_cast<std::uintptr_t>(from), bytes) < bytes) {
                    w.unreadable = true;
                    w.hr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
                    continue;
                }
                if (!linear_detail::guarded_copy(staging->mapped + w.staging_offset, from, bytes)) {
                    w.faulted = true;
                    w.hr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
                    continue;
                }
                any_staged = true;
            }
        }
        if (std::any_of(work.begin(), work.end(), [](const auto& w) { return w.material && FAILED(w.hr); })) {
            std::lock_guard lock(mutex_);
            const auto now = GetTickCount64();
            for (auto* staging : taken) staging->use.finish(false, 0, now);
            for (Work& w : work)
                if (FAILED(w.hr)) refresh_failed(w.dest, *w.copy, w.hr);
            *refused = true;
            return 0;
        }
        if (any_staged) pause_at(pause_after_stage);
        RefreshList* list = nullptr;
        HRESULT list_hr = S_OK;
        bool executed = false;
        UINT64 value = 0;
        if (any_staged) {
            list_hr = acquire_list(&list);
            if (SUCCEEDED(list_hr)) {
                try {
                    ID3D12Resource* previous = nullptr;
                    for (const Work& w : work) {
                        if (FAILED(w.hr) || (!repair_gate && !w.copy->mirror) || w.dest == previous) continue;
                        if (repair_gate) list->mirrors.emplace_back(w.dest);
                        else list->mirrors.push_back(w.copy->mirror);
                        previous = w.dest;
                    }
                } catch (const std::bad_alloc&) { list_hr = E_OUTOFMEMORY; }
            }
            if (SUCCEEDED(list_hr)) {
                // Buffers rest in COMMON: each copy promotes its destination to COPY_DEST on the internal
                // queue, and it decays to COMMON again when this ExecuteCommandLists completes.
                for (const Work& w : work) {
                    if (FAILED(w.hr)) continue;
                    list->list->CopyBufferRegion(w.dest, w.offset, w.staging->buffer, w.staging_offset, w.bytes);
                }
                list_hr = list->list->Close();
            }
            if (SUCCEEDED(list_hr)) {
                std::lock_guard submit(internal_mutex_);
                // The producer wait: the copy runs after every earlier submission that may use a backing, or
                // the submission is refused when one of them has no safe completion order. Decided here, under
                // internal_mutex_, so no refresh can be enqueued between the decision and this copy.
                std::vector<std::pair<ID3D12Fence*, UINT64>> users;
                ID3D12CommandQueue* blocker = nullptr;
                const char* why = "";
                bool safe = true;
                {
                    std::lock_guard lock(mutex_);
                    try {
                        if (repair_gate) {
                            why = repair_source_unavailable(*repair_source);
                            safe = !why && gate_repair_order(queue, repair_gate) == GateRepair::complete;
                            blocker = queue;
                            if (!safe && !why) why = "the arrived gate is no longer eligible for late repair";
                        } else {
                            safe = earlier_users(&users, &blocker, &why);
                        }
                    } catch (const std::bad_alloc&) {
                        list_hr = E_OUTOFMEMORY;  // the refresh fails (stale); nothing is enqueued without its waits
                    }
                    if (SUCCEEDED(list_hr) && !safe) {
                        // Nothing was executed: the list and every staging buffer are free again, and no buffer's
                        // state changes (the next submission compares against the same upload record).
                        list->value = 0;
                        const auto now = GetTickCount64();
                        for (auto* staging : taken) staging->use.finish(false, 0, now);
                        ++totals_.unsafe_refresh_refusals;
                        if (x2w_local::first_calls(unsafe_logged_, 8))
                            x2w_local::logf("x2w-d3d12 linear buffers: submission on queue %p refused: its refresh would have to "
                                            "wait for queue %p (%s), so it has no safe completion order; none of its lists ran",
                                            static_cast<void*>(queue), static_cast<void*>(blocker), why);
                        *refused = true;
                        return 0;
                    }
                    if (SUCCEEDED(list_hr)) totals_.producer_waits += users.size();
                }
                if (SUCCEEDED(list_hr)) {
                    const bool strict = std::any_of(work.begin(), work.end(), [](const auto& w) { return w.material; });
                    for (const auto& [fence, user_value] : users) {
                        const HRESULT hr = internal_queue_->Wait(fence, user_value);
                        if (FAILED(hr) && x2w_local::first_calls(wait_logged_, 4))
                            x2w_local::logf("x2w-d3d12 linear buffers: the refresh queue could not wait for submission 0x%llx (0x%08lx)",
                                            static_cast<unsigned long long>(user_value), static_cast<unsigned long>(hr));
                        if (FAILED(hr) && strict) {
                            list_hr = hr;
                            break;
                        }
                    }
                }
                if (SUCCEEDED(list_hr)) {
                    ID3D12CommandList* lists[] = {list->list};
                    internal_queue_->ExecuteCommandLists(1, lists);
                    executed = true;
                    if (on_write)
                        for (const Work& w : work)
                            if (SUCCEEDED(w.hr)) on_write(w.dest, w.offset, w.bytes);
                    list_hr = internal_queue_->Signal(internal_fence_, internal_value_ + 1);
                    if (SUCCEEDED(list_hr)) value = ++internal_value_;
                }
            }
        }
        if (executed) pause_at(pause_after_execute);

        // Publish under the lock. Two submissions on different threads can snapshot one buffer against the
        // same `uploaded`, stage the title's bytes at different times (X, then the CPU writes Y, then Y),
        // execute in one order (internal_mutex_: Y gets the lower value, X the higher, so the backing ends
        // with X) and publish in the other. Applying both publishes in lock order would leave `uploaded`
        // saying Y while the backing holds X, and no later submission would refresh it. So a buffer
        // remembers the internal value of its last applied publish: a newer one applies its span; an older
        // one arriving after it drops `uploaded` (the backing holds the newer copy's bytes where the spans
        // overlap and the older one's elsewhere), and the next submission copies the whole buffer. Every
        // consumer waits for the higher of the two fence values.
        std::lock_guard lock(mutex_);
        // Executed without a fence value: what it read can never be proven free, so it stays in use.
        const UINT64 held = executed ? ~UINT64{0} : 0;
        if (list) list->value = value ? value : (FAILED(list_hr) ? held : value);
        for (Work& w : work) {
            if (executed && SUCCEEDED(w.hr)) w.staging->use.record_read();
            if (value && SUCCEEDED(w.hr) && w.copy->preserve_gpu_dwords && w.copy->bytes == (32u << 10)) {
                static const bool trace_arguments = x2w_local::env_on("X2W_D3D12_COMPUTE_OUTPUT_TRACE");
                if (trace_arguments && w.offset < 1024 && x2w_local::first_calls(argument_refresh_logged_, 128)) {
                    UINT first = 0;
                    std::memcpy(&first, w.staging->mapped + w.staging_offset, sizeof(first));
                    x2w_local::logf("x2w-cull-refresh gpu=0x%llx queue=%p value=%llu offset=%llu bytes=%llu first=0x%x",
                        w.dest->GetGPUVirtualAddress(), static_cast<void*>(queue), value, w.offset, w.bytes, first);
                }
            }
            if (w.unreadable || w.faulted) {
                if (w.faulted) {
                    ++totals_.copy_faults;
                    refresh_failed(w.dest, *w.copy, w.hr);
                } else {
                    ++totals_.unreadable;
                    if (x2w_local::first_calls(unreadable_logged_, 4))
                        x2w_local::logf("x2w-d3d12 linear buffer %p: title memory %p is no longer readable; its backing "
                                        "keeps the last upload", static_cast<void*>(w.dest), static_cast<const void*>(w.source));
                }
                continue;
            }
            const HRESULT hr = FAILED(w.hr) ? w.hr : list_hr;
            if (FAILED(hr)) {
                refresh_failed(w.dest, *w.copy, hr);
                continue;
            }
            Copied& copy = *w.copy;
            if (value > copy.refresh_value) copy.refresh_value = value;
            // A recording can promote a read-only window while this work is
            // in flight. Publish its fence, but never treat it as the first
            // whole refresh of the promoted backing.
            if (copy.live && w.exact_read) {
                const ReadWindow span{w.offset, w.offset + w.bytes};
                try {
                    if (value < copy.published_value) copy.cpu_spans.erase(span);
                    else {
                        const auto* staged = w.staging->mapped + w.staging_offset;
                        copy.cpu_spans[span].assign(staged, staged + w.bytes);
                    }
                } catch (const std::bad_alloc&) { copy.cpu_spans.erase(span); }
            } else if (copy.live && w.windowed_read && copy.windowed_read) {
                const auto* staged = w.staging->mapped + w.staging_offset;
                for (UINT64 at = w.offset; at < w.offset + w.bytes; at += read_page_bytes) {
                    auto& baseline = copy.read_pages.at(at);
                    if (value < copy.published_value) {
                        baseline.clear();
                        continue;
                    }
                    const auto size = static_cast<std::size_t>((std::min)(read_page_bytes, copy.bytes - at));
                    const auto* page = staged + (at - w.offset);
                    try {
                        baseline.assign(page, page + size);
                    } catch (const std::bad_alloc&) { baseline.clear(); }
                }
            } else if (copy.live && !w.windowed_read && value < copy.published_value &&
                       !linear_detail::mutant("publish-out-of-order")) {
                copy.uploaded.clear();  // an older copy after a newer one: unknown, the next submission copies it all
                ++totals_.reordered_publishes;
            } else if (copy.live && !w.windowed_read) {
                // The refresh updates the CPU baseline once `value` completes; every consumer waits for it. An unknown
                // `uploaded` (empty) is set only by a copy of the whole buffer.
                const bool whole = w.offset == 0 && w.bytes == copy.bytes;
                try {
                    if (copy.uploaded.size() != copy.bytes && (whole || linear_detail::mutant("publish-out-of-order")))
                        copy.uploaded.assign(static_cast<std::size_t>(copy.bytes), 0);
                    if (copy.uploaded.size() == copy.bytes) {
                        std::memcpy(copy.uploaded.data() + w.offset, w.staging->mapped + w.staging_offset,
                                    static_cast<std::size_t>(w.bytes));
                        if (whole) copy.whole_baseline_published = true;
                    }
                } catch (const std::bad_alloc&) {
                    copy.uploaded.clear();  // the next submission copies the whole buffer again
                }
            }
            if (value > copy.published_value) copy.published_value = value;
            // A window refresh may finish publishing after promotion. A mixed
            // GPU writer needs a complete CPU baseline before it can execute.
            copy.stale = copy.preserve_gpu_dwords && copy.uploaded.size() != copy.bytes;
            ++copy.refreshes;
            copy.bytes_copied += w.bytes;
            copy.last_staging = w.staging->id;
            ++totals_.refreshes;
            totals_.bytes_copied += w.bytes;
        }
        // A staging page may feed several copies, including a mix of failed
        // and successful reads. Publish its lifetime once after all baseline
        // reads above; a failed sibling cannot release a submitted page.
        const auto now = GetTickCount64();
        for (auto* staging : taken) staging->use.finish(executed, value, now);
        return value;
    }

    UINT64 trim_staging(UINT64 requested_bytes = 0)
    {
        constexpr UINT64 cache_bytes = 128u << 20;
        constexpr UINT64 min_idle_ms = 2000;
        const bool pressure = requested_bytes != 0;
        const auto now = GetTickCount64();
        if (!pressure && now < next_staging_trim_.load(std::memory_order_relaxed)) return 0;
        std::array<std::unique_ptr<Staging>, 16> retired;
        std::size_t count = 0;
        UINT64 bytes = 0;
        {
            std::lock_guard lock(mutex_);
            if (!pressure) {
                if (now < next_staging_trim_.load(std::memory_order_relaxed)) return 0;
                next_staging_trim_.store(now + 1000, std::memory_order_relaxed);
                if (staging_bytes_ <= cache_bytes) return 0;
            }
            const UINT64 completed = internal_fence_->GetCompletedValue();
            for (auto it = staging_.begin(); it != staging_.end() && count < retired.size();) {
                if (pressure ? bytes >= requested_bytes : staging_bytes_ <= cache_bytes) break;
                const auto& use = (*it)->use;
                if (!(pressure ? use.ready(completed) : use.idle(completed, now, min_idle_ms))) {
                    ++it;
                    continue;
                }
                bytes += (*it)->bytes;
                staging_bytes_ -= (*it)->bytes;
                retired[count++] = std::move(*it);
                it = staging_.erase(it);
            }
        }
        // Release completed resources outside the lock, including before an
        // allocation retry under pressure.
        for (auto& staging : retired) staging.reset();
        if (bytes && x2w_budget::enabled())
            x2w_local::logf("x2w-d3d12 linear staging trimmed %zu completed buffers, %llu bytes%s",
                            count, bytes, pressure ? " for allocation retry" : "");
        return bytes;
    }

    // Takes a staging buffer of at least `bytes` that no submission still reads, for this submission
    // alone (`taken` are the ones it already holds). Called without mutex_: the lock is taken only to
    // choose or publish a buffer; creating one and waiting for a fence happen outside it.
    HRESULT acquire_staging(UINT64 bytes, const std::vector<Staging*>& taken, Staging** out, bool allow_wait)
    {
        const bool early = linear_detail::mutant("reuse-early");
        {
            std::lock_guard lock(mutex_);
            if (const unsigned period = linear_detail::refresh_fault_period();
                period && ++staging_requests_ % period == 2 % period)
                return E_OUTOFMEMORY;  // fixture fault (X2W_TEST_LINEAR_REFRESH_FAIL)
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            bool create = false;
            std::unique_ptr<Staging> replaced;
            ID3D12Fence* fence = nullptr;
            UINT64 value = 0;
            {
                std::lock_guard lock(mutex_);
                Staging* best = nullptr;
                const UINT64 completed = internal_fence_->GetCompletedValue();
                if (completed == linear_detail::StagingUse::pending) return DXGI_ERROR_DEVICE_REMOVED;
                for (const auto& staging : staging_) {
                    if (staging->bytes < bytes || (!early && !staging->use.ready(completed))) continue;
                    if (std::find(taken.begin(), taken.end(), staging.get()) != taken.end()) continue;
                    // The reuse-early mutant takes the most recently used buffer, in flight or not.
                    if (!best || (early ? staging->id > best->id : staging->bytes < best->bytes)) best = staging.get();
                }
                if (best) {
                    ++totals_.staging_reused;
                    best->use.reserve();
                    *out = best;
                    return S_OK;
                }
                if (staging_.size() + creating_ < staging_limit()) {
                    create = true;
                } else {
                    // A completed page that cannot fit this request can make
                    // room for its replacement without waiting on the GPU.
                    auto victim = staging_.end();
                    const Staging* oldest = nullptr;
                    for (auto it = staging_.begin(); it != staging_.end(); ++it) {
                        const auto& candidate = **it;
                        if (candidate.use.ready(completed) && candidate.bytes < bytes) {
                            if (victim == staging_.end() || candidate.bytes > (*victim)->bytes) victim = it;
                        } else if (candidate.use.value > completed && candidate.use.value != linear_detail::StagingUse::pending &&
                                   (!oldest || candidate.use.value < oldest->use.value)) {
                            oldest = &candidate;
                        }
                    }
                    if (victim != staging_.end()) {
                        staging_bytes_ -= (*victim)->bytes;
                        replaced = std::move(*victim);
                        staging_.erase(victim);
                        create = true;
                    } else if (oldest) {
                        fence = internal_fence_;
                        value = oldest->use.value;
                    }
                }
                if (create) ++creating_;
            }
            if (create) {
                replaced.reset();
                return create_staging(bytes, out);
            }
            if (!allow_wait || !fence || attempt) break;
            // The hold-lock mutant waits with mutex_ held, as before the review: other callers block.
            std::unique_lock<std::mutex> held;
            if (linear_detail::mutant("hold-lock")) held = std::unique_lock<std::mutex>(mutex_);
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            const bool reached = event && SUCCEEDED(fence->SetEventOnCompletion(value, event)) &&
                                 WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
            if (event) CloseHandle(event);
            if (!reached) return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        return DXGI_ERROR_WAS_STILL_DRAWING;
    }

    // Called without mutex_ after acquire_staging reserved a place in the pool (creating_).
    HRESULT create_staging(UINT64 bytes, Staging** out)
    {
        auto staging = std::unique_ptr<Staging>(new (std::nothrow) Staging);
        if (!staging) {
            std::lock_guard lock(mutex_);
            --creating_;
            return E_OUTOFMEMORY;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        const UINT64 rounded = (bytes + 0xFFFF) & ~UINT64{0xFFFF};
        const UINT64 size = rounded ? rounded : 0x10000;
        const auto desc = linear_detail::buffer(size, D3D12_RESOURCE_FLAG_NONE);
        const auto allocate = [&]() -> HRESULT {
            static const bool test_oom = x2w_local::env_on("X2W_TEST_LINEAR_STAGING_ALLOC_OOM");
            static std::atomic<unsigned> attempts{0};
            if (test_oom && attempts.fetch_add(1, std::memory_order_relaxed) == 1) return E_OUTOFMEMORY;
            return internal_device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging->buffer));
        };
        HRESULT hr = allocate();
        if (hr == E_OUTOFMEMORY && trim_staging(size)) hr = allocate();
        staging->bytes = size;
        if (SUCCEEDED(hr)) x2w_budget::committed(internal_device_, staging->buffer, D3D12_HEAP_TYPE_UPLOAD,
                                                 x2w_budget::UploadOrigin::linear_staging);
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        if (SUCCEEDED(hr)) hr = staging->buffer->Map(0, &none, &mapped);
        std::lock_guard lock(mutex_);
        --creating_;
        if (FAILED(hr)) return hr;
        staging->mapped = static_cast<unsigned char*>(mapped);
        staging->id = ++staging_ids_;
        staging->use.reserve();
        try {
            staging_.push_back(std::move(staging));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        staging_bytes_ += size;
        ++totals_.staging_created;
        *out = staging_.back().get();
        return S_OK;
    }

    // A refresh list for the internal queue whose last use has completed, or a new one, reset and ours
    // alone. Called without mutex_; the lock covers only the choice and the pool.
    HRESULT acquire_list(RefreshList** out)
    {
        RefreshList* found = nullptr;
        {
            std::lock_guard lock(mutex_);
            const UINT64 completed = internal_fence_->GetCompletedValue();
            if (completed == linear_detail::StagingUse::pending) return DXGI_ERROR_DEVICE_REMOVED;
            for (const auto& list : internal_lists_) {
                if (list->value == ~UINT64{0} || list->value > completed) continue;
                list->value = ~UINT64{0};
                found = list.get();
                break;
            }
        }
        if (found) {
            found->mirrors.clear();
            HRESULT hr = found->allocator->Reset();
            if (SUCCEEDED(hr)) hr = found->list->Reset(found->allocator, nullptr);
            *out = found;  // on failure the caller frees it again under the lock
            return hr;
        }
        auto list = std::make_unique<RefreshList>();
        HRESULT hr = internal_device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&list->allocator));
        if (SUCCEEDED(hr))
            hr = internal_device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, list->allocator, nullptr,
                                                     IID_PPV_ARGS(&list->list));
        if (FAILED(hr)) {
            if (list->list) list->list->Release();
            if (list->allocator) list->allocator->Release();
            return hr;
        }
        list->value = ~UINT64{0};
        std::lock_guard lock(mutex_);
        try {
            internal_lists_.push_back(std::move(list));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        *out = internal_lists_.back().get();
        return S_OK;
    }

    // The submission runs without this buffer's refresh: its backing keeps the last upload.
    void refresh_failed(ID3D12Resource* resource, Copied& copy, HRESULT hr)
    {
        copy.stale = true;
        ++copy.refresh_failures;
        copy.last_refresh_hr = hr;
        ++totals_.refresh_failures;
        totals_.last_refresh_hr = hr;
        if (x2w_local::first_calls(refresh_logged_, 8))
            x2w_local::logf("x2w-d3d12 linear buffers: refresh of %p failed 0x%08lx; the submission runs with its last "
                            "upload (stale)", static_cast<void*>(resource), static_cast<unsigned long>(hr));
    }

    std::mutex mutex_;
    LONG mirror_fault_logged_ = 0;
    LONG argument_refresh_logged_ = 0;
    std::unordered_map<ID3D12Resource*, Record> records_;
    // Submitted GPU writes on a resource without a tracked backing: a later adoption must fail closed.
    std::unordered_set<ID3D12Resource*> untracked_gpu_writes_;
    bool untracked_gpu_write_overflow_ = false;
    std::mutex internal_mutex_;  // the internal queue's ExecuteCommandLists and Signal, in value order
    ID3D12Device* internal_device_ = nullptr;
    ID3D12CommandQueue* internal_queue_ = nullptr;
    ID3D12Fence* internal_fence_ = nullptr;
    UINT64 internal_value_ = 0;  // under internal_mutex_
    bool internal_tried_ = false;
    HRESULT internal_hr_ = S_OK;
    std::vector<std::unique_ptr<RefreshList>> internal_lists_;
    std::vector<std::unique_ptr<Staging>> staging_;
    std::vector<Heap> heaps_;
    std::deque<UserQueue> users_;  // under mutex_; elements never move (their order locks are held outside it)
    SRWLOCK order_fallback_ = SRWLOCK_INIT;  // the order lock of a queue whose record could not be stored
    struct Pause {
        HANDLE reached = nullptr, resume = nullptr;
    };
    std::mutex pause_mutex_;  // fixtures' pauses (a leaf: nothing else is taken under it)
    Pause pauses_[pause_points];
    std::atomic<bool> pauses_armed_{false};
    ID3D12Device* feature_device_ = nullptr;
    HRESULT feature_hr_ = S_FALSE;
    std::atomic<bool> adopted_{false};  // a placed material backing adopted its existing desktop resource
    UINT64 generation_ = 0, staging_ids_ = 0, staging_requests_ = 0;
    std::size_t creating_ = 0;  // staging buffers being created outside the lock
    UINT64 staging_bytes_ = 0;  // under mutex_
    std::atomic<UINT64> next_staging_trim_{0};
    X2wLinearBufferTotals totals_{};
    volatile LONG unreadable_logged_ = 0, wait_logged_ = 0, refresh_logged_ = 0, gpu_write_logged_ = 0, unsafe_logged_ = 0;
    volatile LONG adopt_logged_ = 0;
};

}  // namespace x2w_startup
