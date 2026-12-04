// The wrapper returns tracked resources to COMMON at Close. These two
// auxiliary lists snapshot the declared ranges around the submitted batch.
bool copied_uav_writeback_on()
{
    static const bool enabled = x2w_local::env_on("X2W_COPIED_UAV_WRITEBACK");
    return enabled;
}

void note_copied_uav_write(Pass& pass, ID3D12Resource* resource, UINT64 offset, UINT64 bytes) try
{
    auto& writes = pass.copied_uav_writes;
    if (std::none_of(writes.begin(), writes.end(), [&](const auto& range) {
            return range.resource == resource && range.offset == offset && range.bytes == bytes;
        }))
        writes.push_back({resource, offset, bytes});
} catch (const std::bad_alloc&) {
    static LONG reports;
    if (first_calls(reports, 4)) log("x2w-compute copied UAV writeback could not record its range");
}

class CopiedUavWriteback {
    struct Range {
        x2w_startup::ComPtr<ID3D12Resource> resource;
        UINT64 offset, bytes, snapshot;
        ULONG_PTR title;
        std::vector<ULONG64> identities;
    };
public:
    enum class Publication { pending, succeeded, failed };
    struct Mappings {
        X2WXMemWritebackScope scope{};
        std::unordered_map<ULONG_PTR, ULONG64> pages;
        bool unavailable = false;
    };

    struct Flight {
        x2w_startup::ComPtr<ID3D12Device> device;
        x2w_startup::ComPtr<ID3D12CommandAllocator> allocator;
        x2w_startup::ComPtr<ID3D12GraphicsCommandList> before, after;
        x2w_startup::ComPtr<ID3D12Resource> readback;
        x2w_startup::ComPtr<ID3D12Fence> fence;
        D3D12_COMMAND_LIST_TYPE type{};
        UINT64 capacity = 0, bytes = 0, value = 0;
        bool busy = false, submitted = false, untracked = false;
        std::vector<Range> ranges;
        std::shared_ptr<std::atomic<Publication>> publication;
    };

    static Mappings capture_mappings()
    {
        Mappings mappings;
        mappings.scope = xmem_scope();
        mappings.unavailable = !mappings.scope && GetModuleHandleW(L"xmem.dll");
        return mappings;
    }

    // Capture before the input refresh samples title memory. A remap
    // concurrent with staging must never make a writeback target the new page.
    static void capture_mappings(const std::vector<Pass::CopyRange>& writes, Mappings& mappings) try
    {
        if (!mappings.scope || mappings.unavailable) return;
        constexpr UINT64 page = x2w_xmem_writeback_page_bytes;
        for (const auto& write : writes) {
            const auto title = linear_buffers().writeback_address(write.resource, write.offset, write.bytes);
            if (!title) continue;
            std::vector<ULONG64> identities((title % page + write.bytes + page - 1) / page);
            if (!mappings.scope(title, write.bytes, identities.data(), identities.size(), nullptr, nullptr)) continue;
            const auto first = title & ~(page - 1);
            for (std::size_t i = 0; i < identities.size(); ++i) {
                const auto [it, inserted] = mappings.pages.try_emplace(first + i * page, identities[i]);
                if (!inserted && it->second != identities[i]) it->second = UINT64_MAX;
            }
        }
    } catch (const std::bad_alloc&) { mappings.unavailable = true; }

    Flight* begin(ID3D12CommandQueue* queue, const std::vector<Wrapper*>& wrappers, const Mappings& mappings,
                  const std::shared_ptr<std::atomic<Publication>>& publication = {},
                  const std::vector<Pass::CopyRange>* fragment_writes = nullptr) try
    {
        std::vector<Pass::CopyRange> ranges;
        if (fragment_writes) {
            ranges = *fragment_writes;
        } else {
            for (auto* wrapper : wrappers) {
                const auto* pass = static_cast<const Pass*>(wrapper->own().pass);
                if (!pass) continue;
                const auto& writes = pass->copied_uav_writes;
                ranges.insert(ranges.end(), writes.begin(), writes.end());
            }
        }
        if (ranges.empty()) return nullptr;
        std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) {
            if (a.resource != b.resource) return std::less<ID3D12Resource*>{}(a.resource, b.resource);
            return a.offset < b.offset;
        });
        std::vector<Range> snapshots;
        UINT64 bytes = 0;
        if (mappings.unavailable) return unavailable("could not capture XMem mappings before refresh");
        for (std::size_t first = 0; first < ranges.size();) {
            const auto& start = ranges[first++];
            UINT64 end = start.offset + start.bytes;
            while (first < ranges.size() && ranges[first].resource == start.resource && ranges[first].offset <= end) {
                end = (std::max)(end, ranges[first].offset + ranges[first].bytes);
                ++first;
            }
            const UINT64 length = end - start.offset;
            const auto title = linear_buffers().writeback_address(start.resource, start.offset, length);
            if (!title || !x2w_local::committed_writable(reinterpret_cast<const void*>(title), length)) {
                if (publication) return unavailable("a marker requires every writeback target");
                unavailable("writeback target is not writable");
                continue;
            }
            Range range{x2w_startup::ComPtr<ID3D12Resource>(start.resource), start.offset, length, bytes, title, {}};
            if (mappings.scope) {
                constexpr UINT64 page = x2w_xmem_writeback_page_bytes;
                range.identities.resize((title % page + length + page - 1) / page);
                auto mapped_page = title & ~(page - 1);
                bool known = true;
                for (auto& identity : range.identities) {
                    const auto saved = mappings.pages.find(mapped_page);
                    if (saved == mappings.pages.end() || saved->second == UINT64_MAX) {
                        known = false;
                        break;
                    }
                    identity = saved->second;
                    mapped_page += page;
                }
                if (!known) {
                    if (publication) return unavailable("a marker requires every writeback mapping");
                    unavailable("could not identify the XMem mapping");
                    continue;
                }
            }
            if (length > pool_limit / 2 - bytes) return unavailable("declared ranges exceed readback budget");
            snapshots.push_back(std::move(range));
            bytes += length;
        }
        if (snapshots.empty()) return nullptr;

        std::lock_guard guard(mutex_);
        drain_locked();
        auto* flight = acquire(queue, bytes * 2);
        if (!flight) return unavailable("readback pool or desktop allocation unavailable");
        if (!record(*flight, snapshots, bytes)) return unavailable("could not record readback copies");
        pending_.push_back(flight);
        flight->bytes = bytes;
        flight->ranges = std::move(snapshots);
        flight->publication = publication;
        flight->busy = true;
        return flight;
    } catch (const std::bad_alloc&) { return unavailable("out of host memory"); }

    static void execute(ID3D12CommandQueue* queue, const Flight* flight,
                         const std::vector<ID3D12CommandList*>& lists)
    {
        // Queue wrapper batches contain at most 64 guest lists.
        std::array<ID3D12CommandList*, 66> batch{};
        batch[0] = flight->before.Get();
        std::copy(lists.begin(), lists.end(), batch.begin() + 1);
        batch[lists.size() + 1] = flight->after.Get();
        queue->ExecuteCommandLists(static_cast<UINT>(lists.size() + 2), batch.data());
    }

    void end(ID3D12CommandQueue* queue, Flight* flight)
    {
        if (!flight) return;
        std::lock_guard guard(mutex_);
        if (FAILED(queue->Signal(flight->fence.Get(), ++flight->value))) {
            flight->untracked = true; // The allocator may still be in use.
            finish_publication(*flight, false);
            unavailable("readback fence signal failed");
            return;
        }
        flight->submitted = true;
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return; // A later guest fence or submission will drain it.
        PTP_WAIT wait = CreateThreadpoolWait(&completed_callback, event, nullptr);
        if (!wait || FAILED(flight->fence->SetEventOnCompletion(flight->value, event))) {
            if (wait) CloseThreadpoolWait(wait);
            CloseHandle(event);
            return;
        }
        SetThreadpoolWait(wait, event, nullptr);
    }

    void abandon(Flight* flight)
    {
        if (!flight) return;
        std::lock_guard guard(mutex_);
        if (flight->submitted || flight->untracked) return;
        pending_.erase(std::remove(pending_.begin(), pending_.end(), flight), pending_.end());
        flight->ranges.clear();
        finish_publication(*flight, false);
        flight->busy = false;
    }

    void drain()
    {
        std::lock_guard guard(mutex_);
        drain_locked();
    }

private:
    static constexpr UINT64 pool_limit = 128ull << 20;
    std::mutex mutex_;
    std::vector<std::unique_ptr<Flight>> pool_;
    std::vector<Flight*> pending_;
    UINT64 pool_bytes_ = 0;

    static void CALLBACK completed_callback(PTP_CALLBACK_INSTANCE, void* event, PTP_WAIT wait, TP_WAIT_RESULT);

    static X2WXMemWritebackScope xmem_scope()
    {
        static std::atomic<X2WXMemWritebackScope> cached{};
        if (const auto scope = cached.load()) return scope;
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"xmem.dll", &module);
        if (!module) return nullptr;
        const auto scope = reinterpret_cast<X2WXMemWritebackScope>(GetProcAddress(module, "x2w_xmem_writeback_scope"));
        if (scope) cached.store(scope);
        return scope;
    }

    static Flight* unavailable(const char* reason)
    {
        static LONG reports;
        if (first_calls(reports, 8)) log("x2w-compute copied UAV writeback unavailable: %s", reason);
        return nullptr;
    }

    Flight* acquire(ID3D12CommandQueue* queue, UINT64 bytes)
    {
        x2w_startup::ComPtr<ID3D12Device> device;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) return nullptr;
        const auto type = queue->GetDesc().Type;
        Flight* best = nullptr;
        for (const auto& f : pool_)
            if (!f->busy && f->device.Get() == device.Get() && f->type == type && f->capacity >= bytes &&
                (!best || f->capacity < best->capacity)) best = f.get();
        if (best) return best;
        const UINT64 capacity = (bytes + 0xffff) & ~UINT64{0xffff};
        if (capacity > pool_limit - pool_bytes_) {
            pool_.erase(std::remove_if(pool_.begin(), pool_.end(), [&](const auto& f) {
                if (f->busy) return false;
                pool_bytes_ -= f->capacity;
                return true;
            }), pool_.end());
            if (capacity > pool_limit - pool_bytes_) return nullptr;
        }
        auto f = std::make_unique<Flight>();
        f->device = device;
        f->type = type;
        f->capacity = capacity;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        const auto desc = x2w_startup::linear_detail::buffer(capacity, D3D12_RESOURCE_FLAG_NONE);
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_PPV_ARGS(&f->readback))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f->fence))) ||
            FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&f->allocator)))) return nullptr;
        x2w_budget::committed(device.Get(), f->readback.Get(), D3D12_HEAP_TYPE_READBACK);
        for (auto* list : {std::addressof(f->before), std::addressof(f->after)}) {
            if (FAILED(device->CreateCommandList(0, type, f->allocator.Get(), nullptr, IID_PPV_ARGS(list->GetAddressOf()))) ||
                FAILED((*list)->Close())) return nullptr;
        }
        pool_.push_back(std::move(f));
        pool_bytes_ += capacity;
        return pool_.back().get();
    }

    static bool record(Flight& flight, const std::vector<Range>& ranges, UINT64 bytes)
    {
        if (FAILED(flight.allocator->Reset())) return false;
        UINT64 start = 0;
        for (const auto& list : {flight.before.Get(), flight.after.Get()}) {
            if (FAILED(list->Reset(flight.allocator.Get(), nullptr))) return false;
            for (std::size_t first = 0; first < ranges.size();) {
                auto* resource = ranges[first].resource.Get();
                transition(list, resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                do {
                    const auto& range = ranges[first++];
                    list->CopyBufferRegion(flight.readback.Get(), start + range.snapshot,
                                           resource, range.offset, range.bytes);
                } while (first < ranges.size() && ranges[first].resource.Get() == resource);
                transition(list, resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            if (FAILED(list->Close())) return false;
            start += bytes;
        }
        return true;
    }

    void drain_locked()
    {
        for (auto it = pending_.begin(); it != pending_.end();) {
            auto& f = **it;
            if (!f.submitted) {
                if (f.untracked) it = pending_.erase(it);
                else ++it;
                continue;
            }
            const auto finished = f.fence->GetCompletedValue();
            if (finished < f.value || std::any_of(pending_.begin(), it, [&](const auto* earlier) {
                    return std::any_of(f.ranges.begin(), f.ranges.end(), [&](const auto& b) {
                        return std::any_of(earlier->ranges.begin(), earlier->ranges.end(), [&](const auto& a) {
                            return overlaps(a, b);
                        });
                    });
                })) {
                ++it;
                continue;
            }
            const bool success = finished != UINT64_MAX && publish(f);
            finish_publication(f, success);
            f.ranges.clear();
            f.busy = f.submitted = false;
            it = pending_.erase(it);
        }
    }

    static bool overlaps(const Range& a, const Range& b)
    {
        if (a.title < b.title + b.bytes && b.title < a.title + a.bytes) return true;
        return std::any_of(a.identities.begin(), a.identities.end(), [&](ULONG64 id) {
            return id && std::find(b.identities.begin(), b.identities.end(), id) != b.identities.end();
        });
    }

    static void finish_publication(Flight& flight, bool succeeded)
    {
        if (!flight.publication) return;
        flight.publication->store(succeeded ? Publication::succeeded : Publication::failed);
        flight.publication.reset();
    }

    static bool publish(Flight& f)
    {
        const D3D12_RANGE read{0, f.bytes * 2}, no_writes{0, 0};
        void* data = nullptr;
        if (FAILED(f.readback->Map(0, &read, &data)) || !data) {
            unavailable("could not map completed readback");
            return false;
        }
        const auto scope = xmem_scope();
        bool success = true;
        for (auto& range : f.ranges) {
            const auto* before = static_cast<const unsigned char*>(data) + range.snapshot;
            if (!range.identities.empty() && !scope) {
                unavailable("XMem writeback provider unavailable");
                success = false;
                continue;
            }
            if (!linear_buffers().publish_writeback(range.resource.Get(), range.offset, range.bytes, range.title,
                                                    before, before + f.bytes,
                                                    range.identities.empty() ? nullptr : scope, range.identities)) {
                unavailable("writeback target was retired or remapped");
                success = false;
            }
        }
        f.readback->Unmap(0, &no_writes);
        return success;
    }
};

CopiedUavWriteback& copied_uav_writebacks()
{
    static auto* const manager = new CopiedUavWriteback;
    return *manager;
}

void CALLBACK CopiedUavWriteback::completed_callback(PTP_CALLBACK_INSTANCE, void* event, PTP_WAIT wait, TP_WAIT_RESULT)
{
    copied_uav_writebacks().drain();
    CloseThreadpoolWait(wait);
    CloseHandle(static_cast<HANDLE>(event));
}

void drain_copied_uav_writebacks()
{
    if (copied_uav_writeback_on()) copied_uav_writebacks().drain();
}
