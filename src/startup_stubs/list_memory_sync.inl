// Included after the native draw and copy trackers, before queue_execute.
struct ListTimestampPage {
    static constexpr UINT capacity = 32;
    x2w_startup::ComPtr<ID3D12QueryHeap> heap;
    x2w_startup::ComPtr<ID3D12Resource> results;
    UINT used = 0;
};

struct ListMemorySync {
    u64 address;
    u64 value;
    x2w_startup::MemoryComparison comparison;
    bool wide;
    x2w_startup::MemoryWrite write = x2w_startup::MemoryWrite::literal;
    std::shared_ptr<ListTimestampPage> timestamps;
    UINT query = 0;
};

struct ListMemoryPart {
    x2w_startup::ComPtr<ID3D12GraphicsCommandList> native;
    std::vector<ListMemorySync> waits;
    std::vector<ListMemorySync> writes;
    std::vector<Pass::CopyRange> copied_writes;
};

struct ListMemoryRecording {
    std::vector<ListMemoryPart> earlier;
    std::vector<ListMemorySync> waits;
    std::vector<ListMemorySync> writes;
    std::shared_ptr<ListTimestampPage> timestamp_page;
    bool pending_literal = false;
};

bool list_memory_sync_on()
{
    static const bool enabled = x2w_local::env_on("X2W_D3D12_LIST_MEMORY_SYNC");
    return enabled;
}

bool list_memory_progress_trace()
{
    static const bool enabled = x2w_local::env_on("X2W_D3D12_TRACE_FENCE_PROGRESS");
    return enabled;
}

bool list_memory_late_refresh_on()
{
    static const bool enabled = x2w_local::env_on("X2W_D3D12_LIST_MEMORY_LATE_REFRESH");
    return enabled;
}

HRESULT cut_list_memory_recording(Wrapper* self);

// All supported work-producing virtual calls pass through this hook, except
// the direct slot 51 entry. The state binds listed here record no GPU work.
void note_list_memory_command(Wrapper* self, int slot)
{
    auto& state = self->own();
    if (!list_memory_sync_on() || !state.list_open || state.list_memory_boundary.refusal) return;
    switch (slot) {
    case 9: case 71: case 72: case 73: case 74: case 139: case 148:
        return;
    default:
        if (state.list_memory_recording && state.list_memory_recording->pending_literal &&
            FAILED(cut_list_memory_recording(self))) return;
    }
    switch (slot) {
    case 20: case 21: case 22: case 23: case 24: case 25:
    case 32: case 33: case 34: case 35: case 36: case 37: case 39: case 40:
    case 42: case 43: case 44: case 45:
        return;
    default:
        state.list_memory_boundary.command();
    }
}

ListMemoryRecording* reset_list_memory_sync(Wrapper* self)
{
    self->own().list_memory_boundary = {};
    return std::exchange(self->own().list_memory_recording, nullptr);
}

void dispose_list_memory_recording(ListMemoryRecording* recording)
{
    if (recording) {
        for (const auto& part : recording->earlier) {
            auto* list = part.native.Get();
            if (!list) continue;
            dred_journal_reset(list);
            discard_address_uploads(list);
            discard_mesh_lease_recording(list);
            if (draw_readbacks_enabled()) draw_dumps().discard(list);
            discard_red_producer(list);
        }
    }
    delete recording;
}

HRESULT replay_list_memory_state(Wrapper* self, ID3D12GraphicsCommandList* next);
HRESULT validate_list_memory_replay(Wrapper* self);

HRESULT cut_list_memory_recording(Wrapper* self) try
{
    auto& state = self->own();
    auto& recording = *state.list_memory_recording;
    auto& pass = pass_of(self);
    if (!pass.open_queries.empty()) {
        state.list_memory_boundary.refuse("a memory cut crosses an open desktop query");
        return E_NOTIMPL;
    }
    if (const auto hr = validate_list_memory_replay(self); FAILED(hr)) {
        state.list_memory_boundary.refuse("native state cannot be replayed at the memory cut");
        return hr;
    }
    auto* current = static_cast<ID3D12GraphicsCommandList*>(state.real);
    const auto type = current->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        type != D3D12_COMMAND_LIST_TYPE_COPY) {
        state.list_memory_boundary.refuse("memory cuts are unavailable for this list type");
        return E_NOTIMPL;
    }

    std::vector<std::pair<ID3D12Resource*, depth_states::States>> resource_states;
    for (const auto& item : pass.states)
        resource_states.emplace_back(item.first, tracked_depth_stencil_states(pass, item.first));
    if (recording.earlier.size() == recording.earlier.capacity())
        recording.earlier.reserve(recording.earlier.size() * 2 + 1);
    x2w_startup::ComPtr<ID3D12GraphicsCommandList> next;
    {
        x2w_startup::ExclusiveNoteLock lock(allocator_lock);
        const auto found = list_recordings.find(self);
        if (found == list_recordings.end() || !found->second || !state.list_device) {
            state.list_memory_boundary.refuse("could not locate the allocator for a memory cut");
            return E_FAIL;
        }
        auto& allocator = *found->second;
        if (allocator.memory_fragments.size() == allocator.memory_fragments.capacity())
            allocator.memory_fragments.reserve(allocator.memory_fragments.size() * 2 + 1);
        flush_depth_plane_updates(self, pass);
        for (auto& update : pass.depth_plane_updates) update.depth_written = false;
        for (const auto& item : pass.states) require_state(self, item.first, D3D12_RESOURCE_STATE_COMMON);
        HRESULT hr = current->Close();
        if (FAILED(hr)) allocator.close_failed = true;
        if (SUCCEEDED(hr))
            hr = device_of(state.list_device)->CreateCommandList(state.list_node_mask, type, allocator.real,
                                                               nullptr, IID_PPV_ARGS(next.GetAddressOf()));
        if (FAILED(hr)) {
            state.list_memory_boundary.refuse("could not close or continue a memory cut");
            state.list_open = false;
            state.list_ready = false;
            state.list_close_failed = true;
            state.list_close_hr = hr;
            return hr;
        }
        auto& part = recording.earlier.emplace_back();
        part.native.Attach(current);
        part.waits.swap(recording.waits);
        part.writes.swap(recording.writes);
        part.copied_writes.swap(pass.copied_uav_writes);
        recording.pending_literal = false;
        allocator.memory_fragments.push_back(part.native);
        state.real = next.Detach();
    }
    auto* continuation = static_cast<ID3D12GraphicsCommandList*>(state.real);
    if (indirect_cross_list_copy() && !indirect_copy_tracker().cut(self)) {
        state.list_memory_boundary.refuse("could not retain copied-input provenance at a memory cut");
        return E_OUTOFMEMORY;
    }
    dred_name_list(continuation);
    for (const auto& item : resource_states) require_depth_stencil_states(self, item.first, item.second);
    if (const auto hr = replay_list_memory_state(self, continuation); FAILED(hr)) {
        state.list_memory_boundary.refuse("could not replay native state after a memory cut");
        return hr;
    }
    static LONG cuts;
    if (first_calls(cuts, 16))
        log("x2w-list-sync split list=%p prefix=%p continuation=%p parts=%zu", self, current, continuation,
            recording.earlier.size() + 1);
    state.list_memory_boundary.commands = false;
    return S_OK;
} catch (const std::bad_alloc&) {
    self->own().list_memory_boundary.refuse("could not retain the recording at a memory cut");
    return E_OUTOFMEMORY;
}

void report_list_timestamp_omission(const char* reason, HRESULT hr)
{
    static LONG notices;
    if (first_calls(notices, 8))
        log("x2w-list-sync timestamp omitted, GPU work retained: %s (0x%08lx)", reason,
            static_cast<unsigned long>(hr));
}

HRESULT record_list_timestamp(Wrapper* self, ListMemorySync marker) try
{
    auto& state = self->own();
    auto* list = static_cast<ID3D12GraphicsCommandList*>(state.real);
    auto* device = device_of(state.list_device);
    if (!device || (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT &&
                    list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)) return E_NOTIMPL;
    if (!state.list_memory_recording) state.list_memory_recording = new ListMemoryRecording;
    auto& recording = *state.list_memory_recording;
    auto& page = recording.timestamp_page;
    if (!page || page->used == ListTimestampPage::capacity) {
        auto created = std::make_shared<ListTimestampPage>();
        const D3D12_QUERY_HEAP_DESC queries{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, ListTimestampPage::capacity,
                                            state.list_node_mask};
        auto hr = device->CreateQueryHeap(&queries, IID_PPV_ARGS(created->heap.GetAddressOf()));
        if (FAILED(hr)) return hr;
        const D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_READBACK};
        const auto desc = x2w_startup::linear_detail::buffer(ListTimestampPage::capacity * sizeof(u64),
                                                           D3D12_RESOURCE_FLAG_NONE);
        hr = device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(created->results.GetAddressOf()));
        if (FAILED(hr)) return hr;
        if (!retain_with_recording(self, created->heap) || !retain_with_recording(self, created->results))
            return E_OUTOFMEMORY;
        page = std::move(created);
    }
    marker.timestamps = page;
    marker.query = page->used;
    recording.writes.push_back(std::move(marker));
    const auto index = page->used++;
    list->EndQuery(page->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
    list->ResolveQueryData(page->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index, 1, page->results.Get(),
                           index * sizeof(u64));
    state.list_memory_boundary.commands = true;
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

template<bool Wide, bool Wait>
u64 __stdcall list_memory_operation(u64 receiver, u64 address, u64 argument, u64 fourth, u64 flags, u64, u64, u64)
{
    auto* self = reinterpret_cast<Wrapper*>(receiver);
    auto& state = self->own();
    auto& boundary = state.list_memory_boundary;
    if (!state.list_open) return E_INVALIDARG;
    using x2w_startup::MemoryComparison;
    using x2w_startup::MemoryWrite;
    ListMemorySync marker{address, argument, MemoryComparison::always, Wide};
    if constexpr (Wait) {
        if (!x2w_startup::memory_comparison_valid(static_cast<UINT>(argument))) {
            boundary.refuse("invalid memory comparison");
            return E_INVALIDARG;
        }
        marker.comparison = static_cast<MemoryComparison>(static_cast<UINT>(argument));
        marker.value = fourth;
        if (marker.comparison == MemoryComparison::always) return S_OK;
        if (marker.comparison == MemoryComparison::never) {
            boundary.refuse("a never comparison cannot complete");
            return E_NOTIMPL;
        }
    } else {
        marker.write = x2w_startup::memory_write_kind(Wide, static_cast<UINT>(flags));
        static LONG notices;
        if ((flags || fourth) && first_calls(notices, 10))
            log("x2w-list-sync slot=%d list=%p address=0x%llx flush=0x%x flags=0x%x kind=%u",
                Wide ? x2w_startup::list_write64_slot : x2w_startup::list_write32_slot, self, address,
                static_cast<UINT>(fourth), static_cast<UINT>(flags), static_cast<UINT>(marker.write));
        if (marker.write == MemoryWrite::unknown) {
            report_list_timestamp_omission("unknown bottom-of-pipe write flags", E_NOTIMPL);
            return E_NOTIMPL;
        }
    }
    const auto bytes = Wide ? sizeof(u64) : sizeof(UINT);
    if (!address || address % bytes || address > UINTPTR_MAX - bytes) {
        if (marker.write != MemoryWrite::literal) {
            report_list_timestamp_omission("unaligned or null timestamp destination", E_INVALIDARG);
            return E_INVALIDARG;
        }
        boundary.refuse("unaligned or null memory marker");
        return E_INVALIDARG;
    }
    if (marker.write != MemoryWrite::literal) {
        if (state.list_memory_recording && state.list_memory_recording->pending_literal) {
            const auto hr = cut_list_memory_recording(self);
            if (FAILED(hr)) return hr;
        }
        const auto hr = record_list_timestamp(self, std::move(marker));
        if (FAILED(hr)) report_list_timestamp_omission("could not record the native query", hr);
        return hr;
    }
    try {
        if (!state.list_memory_recording) state.list_memory_recording = new ListMemoryRecording;
        if (boundary.refusal) return E_NOTIMPL;
        if constexpr (Wait) {
            if (boundary.commands || state.list_memory_recording->pending_literal) {
                const auto hr = cut_list_memory_recording(self);
                if (FAILED(hr)) return hr;
            }
        }
        auto& markers = Wait ? state.list_memory_recording->waits : state.list_memory_recording->writes;
        markers.push_back(marker);
        if constexpr (!Wait) state.list_memory_recording->pending_literal = true;
    } catch (const std::bad_alloc&) {
        boundary.refuse("could not record a memory marker");
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

// Serialize the multi-call encoding of one guest queue operation against
// its own submissions, Signal, Wait and Present. Distinct queue locks are
// independent so that a producer can run while a consumer holds a GPU gate.
class ListMemoryQueueOrder {
public:
    explicit ListMemoryQueueOrder(Wrapper* queue)
        : lock_(list_memory_sync_on() ? &queue->own().list_memory_queue_lock : nullptr)
    {
        if (lock_) AcquireSRWLockExclusive(lock_);
    }
    ListMemoryQueueOrder(const ListMemoryQueueOrder&) = delete;
    ListMemoryQueueOrder& operator=(const ListMemoryQueueOrder&) = delete;
    ~ListMemoryQueueOrder() { if (lock_) ReleaseSRWLockExclusive(lock_); }

private:
    SRWLOCK* lock_;
};

class ListMemoryFlights {
    using GateSnapshot = x2w_startup::LinearBuffers::GateSnapshot;
    using GateRepair = x2w_startup::LinearBuffers::GateRepair;
    struct LateRepair {
        std::shared_ptr<GateSnapshot> proof;
        x2w_startup::ComPtr<ID3D12CommandQueue> queue;
        x2w_startup::ComPtr<ID3D12Fence> gate;
        ListMemorySync operation;
        X2WXMemWritebackScope scope;
        ULONG64 identity;
        mutable u64 observed;
        ULONGLONG queued_at;
        mutable const char* retry_reason = "worker has not attempted the repair";
        mutable std::atomic<GateRepair> result{GateRepair::retry};
    };
    using LateRepairs = x2w_startup::DeferredQueue<LateRepair>;

public:
    struct RefreshObservation {
        ListMemorySync operation;
        ULONG64 identity = 0;
        u64 actual = 0;
        bool preceded_by_write = false;
    };

    struct Marker {
        ListMemorySync operation;
        ULONG64 identity = 0;
        bool blocked_logged = false;
        bool refresh_guard = false;
        u64 refresh_value = 0;
    };
    struct Flight {
        x2w_startup::ComPtr<ID3D12Device> device;
        x2w_startup::ComPtr<ID3D12CommandQueue> queue;
        x2w_startup::ComPtr<ID3D12Fence> before_gate, gate, retired;
        std::vector<Marker> markers;
        std::size_t next_marker = 0;
        std::unique_ptr<Flight> next;
        std::shared_ptr<GateSnapshot> refresh_proof;
        std::shared_ptr<const LateRepair> late_repair;
        std::shared_ptr<std::atomic<CopiedUavWriteback::Publication>> copied_publication;
        std::vector<std::shared_ptr<std::atomic<CopiedUavWriteback::Publication>>> preceding_publications;
        X2WXMemWritebackScope scope = nullptr;
        u64 gpu_base = 0, qpc_base = 0, gpu_frequency = 0, qpc_frequency = 0;
        bool write = false;
        bool timestamp_only = false;
        const char* late_repair_refusal = "no guarded CPU input";
        bool same_queue_reported = false;
        bool released = false;
    };

    static bool has_literal_write(const std::vector<ListMemorySync>& markers)
    {
        return std::any_of(markers.begin(), markers.end(), [](const auto& marker) { return !marker.timestamps; });
    }

    static bool observe_refresh_waits(ID3D12CommandQueue* queue, std::vector<RefreshObservation>& observations,
                                      bool verify = false)
    {
        const auto scope = marker_scope();
        const bool usable = scope || !GetModuleHandleW(L"xmem.dll");
        std::size_t satisfied = 0, preceded = 0, invalid = 0, changed = 0;
        for (auto& observation : observations) {
            const auto& op = observation.operation;
            const SIZE_T length = op.wide ? sizeof(u64) : sizeof(UINT);
            Access item{op, false};
            if (usable && scope) {
                if (verify || scope(op.address, length, &observation.identity, 1, nullptr, nullptr))
                    if (!scope(op.address, length, &observation.identity, 1, access, &item)) item.accessed = false;
            } else if (usable) {
                access(&item);
            }
            const bool met = item.accessed &&
                x2w_startup::memory_wait_met(op.wide, op.comparison, item.actual, op.value);
            satisfied += met;
            invalid += !item.accessed;
            preceded += observation.preceded_by_write;
            changed += verify && item.accessed && item.actual != observation.actual;
            if (!verify) observation.actual = item.actual;
            static LONG details;
            if (list_memory_progress_trace() && first_calls(details, 96))
                log("x2w-list-sync refresh %s native=%p address=0x%llx actual=0x%llx reference=0x%llx compare=%u met=%d preceding_write=%d",
                    verify ? "verify" : "sample", queue, op.address, item.actual, op.value,
                    static_cast<UINT>(op.comparison), met, observation.preceded_by_write);
        }
        const bool ready = satisfied == observations.size() && !preceded && !changed;
        static LONG accepted, refused;
        if ((!ready || list_memory_progress_trace()) && first_calls(ready ? accepted : refused, 32))
            log("x2w-list-sync refresh %s native=%p waits=%zu satisfied=%zu preceding_writes=%zu inaccessible=%zu changed=%zu decision=%s",
                verify ? "verify" : "sample", queue, observations.size(), satisfied, preceded, invalid, changed,
                ready ? "ready" : "defer-required");
        return ready;
    }

    HRESULT prepare(ID3D12CommandQueue* queue, const std::vector<ListMemorySync>& markers, bool write,
                    std::unique_ptr<Flight>& flight, const std::vector<RefreshObservation>& refresh = {},
                    const std::shared_ptr<GateSnapshot>& proof = {}, const char* late_repair_refusal = nullptr) try
    {
        if (markers.empty()) return S_OK;
        auto work = std::make_unique<Flight>();
        work->timestamp_only = write && !has_literal_write(markers);
        work->scope = marker_scope();
        if (!work->scope && GetModuleHandleW(L"xmem.dll")) return E_NOINTERFACE;
        work->queue = queue;
        work->write = write;
        work->refresh_proof = proof;
        if (!write && proof) {
            work->late_repair_refusal = late_repair_refusal;
            if (!work->late_repair_refusal && (refresh.size() != 1 || markers.size() != 1))
                work->late_repair_refusal = "more than one memory wait in the batch";
        }
        work->markers.reserve(markers.size());
        for (const auto& value : markers) {
            Marker marker{value};
            if (!x2w_local::committed_writable(reinterpret_cast<const void*>(value.address), bytes(marker)) ||
                (work->scope && !work->scope(value.address, bytes(marker), &marker.identity, 1, nullptr, nullptr))) {
                if (!value.timestamps) return E_ACCESSDENIED;
                report_list_timestamp_omission("timestamp destination is unavailable", E_ACCESSDENIED);
                continue;
            }
            if (!write && !refresh.empty()) {
                const auto observed = std::find_if(refresh.begin(), refresh.end(), [&](const auto& sample) {
                    const auto& op = sample.operation;
                    return op.address == value.address && op.wide == value.wide && op.value == value.value &&
                           op.comparison == value.comparison;
                });
                if (observed == refresh.end() || marker.identity != observed->identity) return E_ACCESSDENIED;
                marker.refresh_guard = true;
                marker.refresh_value = observed->actual;
            }
            work->markers.push_back(marker);
        }
        if (work->markers.empty()) return S_OK;
        if (std::any_of(work->markers.begin(), work->markers.end(), [](const auto& marker) {
                return marker.operation.write == x2w_startup::MemoryWrite::system_timestamp;
            })) {
            LARGE_INTEGER qpc_frequency{};
            if (QueryPerformanceFrequency(&qpc_frequency) &&
                SUCCEEDED(queue->GetTimestampFrequency(&work->gpu_frequency)) &&
                SUCCEEDED(queue->GetClockCalibration(&work->gpu_base, &work->qpc_base)))
                work->qpc_frequency = static_cast<u64>(qpc_frequency.QuadPart);
        }
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(work->device.GetAddressOf())))) return E_FAIL;
        HRESULT hr = work->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(work->before_gate.GetAddressOf()));
        if (SUCCEEDED(hr) && !work->timestamp_only)
            hr = work->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(work->gate.GetAddressOf()));
        if (SUCCEEDED(hr) && !work->timestamp_only)
            hr = work->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(work->retired.GetAddressOf()));
        if (FAILED(hr)) return hr;
        flight = std::move(work);
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

    // A gate starts with a native Signal. A CPU value read or store can only
    // occur after that Signal reaches the actual position in this queue.
    HRESULT arm(std::unique_ptr<Flight> flight)
    {
        if (!flight) return S_OK;
        std::lock_guard guard(mutex_);
        if (!running_ && !start()) {
            if (flight->timestamp_only) report_list_timestamp_omission("could not start the queue marker worker", E_FAIL);
            else fail(*flight, "could not start the queue marker worker");
            return E_FAIL;
        }
        if (flight->timestamp_only) {
            const auto hr = flight->queue->Signal(flight->before_gate.Get(), 1);
            if (FAILED(hr)) {
                report_list_timestamp_omission("could not signal the timestamp readback completion", hr);
                return hr;
            }
            auto* link = &pending_;
            while (*link) link = &(*link)->next;
            *link = std::move(flight);
            return S_OK;
        }
        if (flight->write) report_same_queue(*flight);
        static LONG enqueued;
        if (list_memory_progress_trace() && first_calls(enqueued, 64)) {
            const auto& op = flight->markers.front().operation;
            log("x2w-list-sync gate queued native=%p %s address=0x%llx value=0x%llx compare=%u markers=%zu",
                flight->queue.Get(), flight->write ? "write" : "wait", op.address, op.value,
                static_cast<UINT>(op.comparison), flight->markers.size());
        }
        HRESULT hr = flight->queue->Signal(flight->before_gate.Get(), 1);
        if (SUCCEEDED(hr)) hr = flight->queue->Wait(flight->gate.Get(), 1);
        const bool enqueued_gate = SUCCEEDED(hr);
        if (SUCCEEDED(hr)) hr = flight->queue->Signal(flight->retired.Get(), 1);
        if (FAILED(hr)) {
            fail(*flight, "could not arm the desktop queue marker");
            if (!enqueued_gate) return hr;
        }
        flight->next = std::move(pending_);
        pending_ = std::move(flight);
        return hr;
    }

    bool idle()
    {
        std::lock_guard guard(mutex_);
        return !running_;
    }

    void drain_timestamps()
    {
        std::lock_guard guard(mutex_);
        auto* link = &pending_;
        while (*link) {
            if ((*link)->timestamp_only && finish_timestamps(**link)) {
                auto finished = std::move(*link);
                *link = std::move(finished->next);
            } else {
                link = &(*link)->next;
            }
        }
    }

private:
    static SIZE_T bytes(const Marker& marker) { return marker.operation.wide ? sizeof(u64) : sizeof(UINT); }

    static X2WXMemWritebackScope marker_scope()
    {
        static std::atomic<X2WXMemWritebackScope> cached{};
        if (const auto found = cached.load()) return found;
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"xmem.dll", &module)) return nullptr;
        const auto found = reinterpret_cast<X2WXMemWritebackScope>(GetProcAddress(module, "x2w_xmem_writeback_scope"));
        if (found) cached.store(found);
        return found;
    }

    struct Access {
        const ListMemorySync& marker;
        bool write;
        bool accessed = false;
        u64 actual = 0;
    };
    static void access(void* context) noexcept
    {
        auto& item = *static_cast<Access*>(context);
        const auto& op = item.marker;
        __try {
            if (op.wide) {
                auto* address = reinterpret_cast<volatile LONG64*>(op.address);
                if (item.write) InterlockedExchange64(address, static_cast<LONG64>(op.value));
                else item.actual = static_cast<u64>(*address);
            } else {
                auto* address = reinterpret_cast<volatile LONG*>(op.address);
                if (item.write) InterlockedExchange(address, static_cast<LONG>(op.value));
                else item.actual = static_cast<UINT>(*address);
            }
            item.accessed = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    static bool ready(Flight& flight, bool& invalid, LateRepairs* repairs = nullptr)
    {
        const UINT64 done = flight.before_gate->GetCompletedValue();
        if (!done || done == UINT64_MAX) return false;
        if (flight.copied_publication || !flight.preceding_publications.empty()) {
            drain_copied_uav_writebacks();
            using Publication = CopiedUavWriteback::Publication;
            const auto check = [&](const auto& ticket) {
                if (!ticket) return true;
                const auto status = ticket->load();
                invalid |= status == Publication::failed;
                return status == Publication::succeeded;
            };
            if (!check(flight.copied_publication)) return false;
            for (const auto& ticket : flight.preceding_publications)
                if (!check(ticket)) return false;
        }
        while (flight.next_marker < flight.markers.size()) {
            auto& marker = flight.markers[flight.next_marker];
            auto operation = marker.operation;
            if (flight.late_repair) {
                const auto result = flight.late_repair->result.load(std::memory_order_acquire);
                if (result == GateRepair::retry) return false;
                flight.late_repair.reset();
                if (result != GateRepair::complete) {
                    invalid = true;
                    return false;
                }
                // The repair worker released this exact gate while holding the submit lock.
                flight.released = true;
                return true;
            }
            if (operation.timestamps && !read_timestamp(flight, operation)) {
                ++flight.next_marker;
                continue;
            }
            const auto at_marker = [&] {
                Access item{operation, flight.write};
                if (flight.scope) {
                    if (!flight.scope(operation.address, bytes(marker), &marker.identity, 1, access, &item))
                        item.accessed = false;
                } else {
                    access(&item);
                }
                return item;
            };
            const auto item = at_marker();
            if (!item.accessed) {
                if (operation.timestamps) {
                    report_list_timestamp_omission("timestamp destination changed before publication", E_ACCESSDENIED);
                    ++flight.next_marker;
                    continue;
                }
                invalid = true;
                return false;
            }
            if (marker.refresh_guard && item.actual != marker.refresh_value) {
                const bool advanced = operation.comparison == x2w_startup::MemoryComparison::greater_equal &&
                    item.actual > marker.refresh_value &&
                    x2w_startup::memory_wait_met(operation.wide, operation.comparison, item.actual, operation.value);
                bool verified = advanced && flight.refresh_proof && linear_buffers().gate_snapshot_matches(*flight.refresh_proof);
                if (verified) {
                    const auto confirmed = at_marker();
                    verified = confirmed.accessed && confirmed.actual == item.actual;
                }
                static LONG verified_advances;
                if (!verified || first_calls(verified_advances, 8))
                    log("x2w-list-sync refresh native=%p address=0x%llx changed after staging from 0x%llx to 0x%llx, copied inputs %s",
                        flight.queue.Get(), operation.address, marker.refresh_value, item.actual, verified ? "verified" : "unproven");
                if (!verified) {
                    if (advanced && !flight.late_repair_refusal && repairs) {
                        try {
                            auto repair = std::make_shared<LateRepair>();
                            repair->proof = flight.refresh_proof;
                            repair->queue = flight.queue;
                            repair->gate = flight.gate;
                            repair->operation = operation;
                            repair->scope = flight.scope;
                            repair->identity = marker.identity;
                            repair->observed = item.actual;
                            repair->queued_at = GetTickCount64();
                            const auto admission = repairs->try_enqueue(flight.queue.Get(), repair);
                            if (admission == x2w_startup::DeferredQueueAdmission::full) return false;
                            if (admission == x2w_startup::DeferredQueueAdmission::accepted) {
                                flight.late_repair = std::move(repair);
                                log("x2w-list-sync late refresh queued native=%p address=0x%llx value=0x%llx",
                                    flight.queue.Get(), operation.address, item.actual);
                                return false;
                            }
                        } catch (const std::bad_alloc&) {
                            // The private native gate stays closed if no repair can be tracked.
                        }
                    }
                    if (list_memory_late_refresh_on()) {
                        const char* refusal = flight.late_repair_refusal;
                        if (!advanced) refusal = "marker did not advance under greater-equal";
                        if (!refusal) refusal = "worker could not retain the refresh";
                        log("x2w-list-sync late refresh unavailable native=%p address=0x%llx compare=%u reason=%s",
                            flight.queue.Get(), operation.address, static_cast<UINT>(operation.comparison), refusal);
                    }
                    invalid = true;
                    return false;
                }
            }
            if (!flight.write &&
                !x2w_startup::memory_wait_met(operation.wide, operation.comparison, item.actual, operation.value)) {
                static LONG blocked;
                if (!marker.blocked_logged && list_memory_progress_trace()) {
                    marker.blocked_logged = true;
                    if (first_calls(blocked, 64))
                        log("x2w-list-sync gate blocked native=%p address=0x%llx actual=0x%llx reference=0x%llx compare=%u",
                            flight.queue.Get(), operation.address, item.actual, operation.value,
                            static_cast<UINT>(operation.comparison));
                }
                return false;
            }
            static LONG reached;
            if (!operation.timestamps && list_memory_progress_trace() && first_calls(reached, 64))
                log("x2w-list-sync gate reached native=%p %s address=0x%llx actual=0x%llx reference=0x%llx",
                    flight.queue.Get(), flight.write ? "write" : "wait", operation.address,
                    flight.write ? operation.value : item.actual, operation.value);
            ++flight.next_marker;
        }
        return true;
    }

    static bool read_timestamp(const Flight& flight, ListMemorySync& operation)
    {
        if (operation.write == x2w_startup::MemoryWrite::system_timestamp && !flight.qpc_frequency) {
            report_list_timestamp_omission("system clock calibration unavailable", E_NOTIMPL);
            return false;
        }
        const SIZE_T offset = operation.query * sizeof(u64);
        const D3D12_RANGE range{offset, offset + sizeof(u64)};
        void* mapped = nullptr;
        auto* resource = operation.timestamps->results.Get();
        const auto hr = resource->Map(0, &range, &mapped);
        if (FAILED(hr)) {
            report_list_timestamp_omission("native timestamp readback could not be mapped", hr);
            return false;
        }
        u64 gpu = 0;
        std::memcpy(&gpu, static_cast<const unsigned char*>(mapped) + offset, sizeof(gpu));
        const D3D12_RANGE written{0, 0};
        resource->Unmap(0, &written);
        operation.value = operation.write == x2w_startup::MemoryWrite::gpu_timestamp ? gpu :
            x2w_startup::memory_system_timestamp(gpu, flight.gpu_base, flight.qpc_base,
                                                flight.gpu_frequency, flight.qpc_frequency);
        return true;
    }

    static bool finish_timestamps(Flight& flight)
    {
        bool invalid = false;
        return ready(flight, invalid) || FAILED(flight.device->GetDeviceRemovedReason());
    }

    void report_same_queue(const Flight& writer)
    {
        for (auto* wait = pending_.get(); wait; wait = wait->next.get()) {
            if (wait->queue.Get() != writer.queue.Get() || wait->write || wait->released || wait->same_queue_reported)
                continue;
            for (const auto& marker : wait->markers) {
                const auto at = marker.operation.address;
                if (std::any_of(writer.markers.begin(), writer.markers.end(), [&](const auto& write) {
                    if (write.operation.timestamps) return false;
                    const auto to = write.operation.address;
                    return to < at + bytes(marker) && at < to + bytes(write);
                })) {
                    log("x2w-list-sync queue=%p: a later producer cannot pass the earlier memory wait at 0x%llx",
                        writer.queue.Get(), at);
                    wait->same_queue_reported = true;
                    break;
                }
            }
        }
    }

    static void fail(Flight& flight, const char* why)
    {
        log("x2w-list-sync queue=%p %s: %s", flight.queue.Get(), flight.write ? "write" : "wait", why);
        // Already queued consumers cannot safely be released with invalid
        // bytes. Remove the failed device so the private GPU gate cannot hang
        // the queue or expose a successful signal after the failure.
        x2w_startup::ComPtr<ID3D12Device5> removable;
        if (SUCCEEDED(flight.device.As(&removable))) removable->RemoveDevice();
    }

    struct ThreadContext { ListMemoryFlights* self; HMODULE module; };
    static DWORD WINAPI serve(void* raw)
    {
        const auto context = *static_cast<ThreadContext*>(raw);
        delete static_cast<ThreadContext*>(raw);
        context.self->run();
        FreeLibraryAndExitThread(context.module, 0);
    }

    bool start()
    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&serve), &module))
            return false;
        auto* context = new (std::nothrow) ThreadContext{this, module};
        const HANDLE thread = context ? CreateThread(nullptr, 0, serve, context, 0, nullptr) : nullptr;
        if (!thread) {
            delete context;
            FreeLibrary(module);
            return false;
        }
        CloseHandle(thread);
        running_ = true;
        return true;
    }

    static Access read_late_marker(const LateRepair& repair)
    {
        const auto& op = repair.operation;
        Access value{op, false};
        ULONG64 identity = repair.identity;
        if (repair.scope) {
            const SIZE_T length = op.wide ? sizeof(u64) : sizeof(UINT);
            if (!repair.scope(op.address, length, &identity, 1, access, &value)) value.accessed = false;
        } else {
            access(&value);
        }
        return value;
    }

    static GateRepair attempt_late_repair(const LateRepair& repair)
    {
        // A guest submission can hold this order lock while arming its marker.
        std::unique_lock lock(linear_material_submit_mutex(), std::try_to_lock);
        if (!lock.owns_lock()) {
            repair.retry_reason = "another submission holds the shared order lock";
            return GateRepair::retry;
        }

        const auto& op = repair.operation;
        const auto usable = [&](const Access& value, u64 minimum) {
            return value.accessed && value.actual >= minimum &&
                x2w_startup::memory_wait_met(op.wide, op.comparison, value.actual, op.value);
        };
        const auto before = read_late_marker(repair);
        if (!usable(before, repair.observed)) {
            log("x2w-list-sync late refresh lost the original marker native=%p address=0x%llx minimum=0x%llx actual=0x%llx accessible=%d",
                repair.queue.Get(), op.address, repair.observed, before.actual, before.accessed);
            return GateRepair::failed;
        }
        repair.observed = before.actual;

        const auto invalidate_copy = +[](ID3D12Resource* resource, UINT64 offset, UINT64 bytes) {
            indirect_copy_tracker().invalidate(resource, offset, bytes);
        };
        const auto result = linear_buffers().repair_gate_snapshot(*repair.proof, repair.queue.Get(), repair.gate.Get(),
            indirect_cross_list_copy() ? invalidate_copy : nullptr);
        if (result == GateRepair::source_changed) {
            // Re-freeze the changed bytes while this already satisfied predicate keeps the consumer gated.
            repair.retry_reason = "source bytes changed during the copy";
            return GateRepair::retry;
        }
        if (result == GateRepair::retry) repair.retry_reason = "earlier access on a different queue is still pending";
        if (result != GateRepair::complete) return result;

        const auto after = read_late_marker(repair);
        HRESULT hr = E_ACCESSDENIED;
        if (usable(after, before.actual)) {
            if (after.actual > before.actual) {
                repair.observed = after.actual;
                repair.retry_reason = "the marker advanced during verification";
                static LONG advances;
                if (first_calls(advances, 16))
                    log("x2w-list-sync late refresh rechecking advanced marker native=%p address=0x%llx from=0x%llx to=0x%llx",
                        repair.queue.Get(), op.address, before.actual, after.actual);
                return GateRepair::retry;
            }
            hr = repair.gate->Signal(1);
        }
        if (FAILED(hr)) {
            log("x2w-list-sync late refresh release failed native=%p address=0x%llx expected=0x%llx actual=0x%llx accessible=%d hr=0x%08lx",
                repair.queue.Get(), op.address, before.actual, after.actual, after.accessed, static_cast<unsigned long>(hr));
            return GateRepair::failed;
        }
        log("x2w-list-sync late refresh released native=%p address=0x%llx value=0x%llx",
            repair.queue.Get(), op.address, after.actual);
        return GateRepair::complete;
    }

    void run()
    {
        std::unique_ptr<LateRepairs> repairs;
        if (list_memory_late_refresh_on()) {
            try {
                repairs = std::make_unique<LateRepairs>(64, [](const void*, const LateRepair& repair) {
                    constexpr ULONGLONG retry_ms = 2000;
                    if (GetTickCount64() - repair.queued_at >= retry_ms) {
                        log("x2w-list-sync late refresh timed out native=%p address=0x%llx value=0x%llx reason=%s",
                            repair.queue.Get(), repair.operation.address, repair.observed, repair.retry_reason);
                        repair.result.store(GateRepair::failed, std::memory_order_release);
                        return x2w_startup::DeferredQueueAttempt::complete;
                    }
                    auto result = GateRepair::failed;
                    try {
                        result = attempt_late_repair(repair);
                    } catch (...) {
                        // No native consumer may observe this attempt as successful.
                    }
                    if (result == GateRepair::retry) return x2w_startup::DeferredQueueAttempt::retry;
                    if (result == GateRepair::failed)
                        log("x2w-list-sync late refresh could not prove copied inputs native=%p address=0x%llx",
                            repair.queue.Get(), repair.operation.address);
                    repair.result.store(result, std::memory_order_release);
                    return x2w_startup::DeferredQueueAttempt::complete;
                });
            } catch (const std::exception&) {
                log("x2w-list-sync could not start the late refresh worker");
            }
        }
        for (;;) {
            {
                std::lock_guard guard(mutex_);
                auto* link = &pending_;
                while (*link) {
                    auto& flight = **link;
                    if (flight.timestamp_only) {
                        if (finish_timestamps(flight)) {
                            auto finished = std::move(*link);
                            *link = std::move(finished->next);
                        } else {
                            link = &flight.next;
                        }
                        continue;
                    }
                    bool invalid = false;
                    const char* failure = "title marker or its required copied UAV writeback was unavailable";
                    if (!flight.released && ready(flight, invalid, repairs.get()) && !flight.released) {
                        if (SUCCEEDED(flight.gate->Signal(1))) {
                            flight.released = true;
                        } else {
                            invalid = true;
                            failure = "could not release the desktop queue marker";
                        }
                    }
                    if (invalid) {
                        fail(flight, failure);
                        flight.released = true;
                    }
                    if (flight.retired->GetCompletedValue() || FAILED(flight.device->GetDeviceRemovedReason())) {
                        auto finished = std::move(*link);
                        *link = std::move(finished->next);
                    } else {
                        link = &flight.next;
                    }
                }
                if (!pending_) {
                    running_ = false;
                    return;
                }
            }
            Sleep(1);
        }
    }

    std::mutex mutex_;
    std::unique_ptr<Flight> pending_;
    bool running_ = false;
};

ListMemoryFlights& list_memory_flights()
{
    static ListMemoryFlights flights;
    return flights;
}

void drain_list_timestamps()
{
    if (list_memory_sync_on()) list_memory_flights().drain_timestamps();
}

extern "C" __declspec(dllexport) BOOL x2w_d3d12_list_memory_idle() { return list_memory_flights().idle(); }
