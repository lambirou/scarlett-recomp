#include "startup_stubs/list_memory_sync.h"
#include "startup_stubs/linear_buffer_backing.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_set>

using Microsoft::WRL::ComPtr;
using namespace x2w_startup;
using Word = std::uint64_t;

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(IUnknown*, const void*, REFIID, void**);
extern "C" __declspec(dllimport) BOOL x2w_d3d12_list_memory_idle();
extern "C" __declspec(dllimport) bool x2w_d3d12_linear_buffer_info(void*, X2wLinearBufferInfo*);
extern "C" __declspec(dllimport) bool x2w_d3d12_linear_buffer_test_pause(unsigned, void*, void*);
extern "C" __declspec(dllimport) void* WINAPI XMemVirtualAlloc(void*, SIZE_T, DWORD, ULONGLONG, DWORD);
extern "C" __declspec(dllimport) BOOL WINAPI XMemAllocatePhysicalPages(ULONG_PTR, PULONG_PTR, PULONG_PTR);
extern "C" __declspec(dllimport) void* WINAPI XMemMapPhysicalPages(void*, ULONG_PTR, const ULONG_PTR*);

template<class T> Word arg(T* address) { return reinterpret_cast<Word>(address); }

Word invoke(void* object, unsigned index, Word a = 0, Word b = 0, Word c = 0, Word d = 0, Word e = 0,
            Word f = 0, Word g = 0)
{
    using Slot = Word (WINAPI*)(void*, Word, Word, Word, Word, Word, Word, Word);
    return reinterpret_cast<Slot>((*static_cast<void***>(object))[index])(object, a, b, c, d, e, f, g);
}

bool ok(Word value) { return SUCCEEDED(static_cast<HRESULT>(value)); }

void submit(void* queue, void* list)
{
    void* lists[] = {list};
    invoke(queue, 10, 1, arg(lists));
}

template<class Predicate> bool eventually(Predicate predicate)
{
    const auto deadline = GetTickCount64() + 5000;
    while (!predicate()) {
        if (GetTickCount64() >= deadline) return false;
        Sleep(1);
    }
    return true;
}

bool compare_checks()
{
    return memory_wait_met(false, MemoryComparison::equal, 0xabcdef0000000017, 0x17) &&
        !memory_wait_met(true, MemoryComparison::equal, 0xabcdef0000000017, 0x17) &&
        memory_wait_met(true, MemoryComparison::greater_equal, 0x100000000, 0x100000000) &&
        memory_wait_met(true, MemoryComparison::less, 1, 2) &&
        !memory_wait_met(true, MemoryComparison::less_equal, 3, 2) &&
        memory_wait_met(false, MemoryComparison::not_equal, 1, 2) &&
        memory_wait_met(false, MemoryComparison::greater, 2, 1) &&
        !memory_wait_met(true, MemoryComparison::never, 1, 1) && !memory_comparison_valid(8);
}

bool timestamp_checks()
{
    return memory_write_kind(false, 0) == MemoryWrite::literal &&
        memory_write_kind(false, 1) == MemoryWrite::unknown &&
        memory_write_kind(true, 1) == MemoryWrite::gpu_timestamp &&
        memory_write_kind(true, 2) == MemoryWrite::system_timestamp &&
        memory_write_kind(true, 3) == MemoryWrite::unknown &&
        memory_system_timestamp(1005, 1000, 2000, 2, 4) == 2010 &&
        memory_system_timestamp(995, 1000, 2000, 2, 4) == 1990 &&
        memory_system_timestamp(UINT64_MAX - 1, UINT64_MAX - 3, 2000, 4, 10) == 2005 &&
        memory_system_timestamp(0, 10, 1, 1, 2) == 0 &&
        memory_system_timestamp(10, 0, 1, 0, 2) == 0;
}

int check_window_growth(IDXGIAdapter* adapter)
{
    constexpr UINT64 xmem_page_bytes = 65536;
    constexpr UINT64 refresh_page_bytes = 4096;
    constexpr Word staged = 0xbe4567ee1234fabc;
    constexpr Word repaired = 0x87654bbacda12345;
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) return 77;
    auto* title = static_cast<Word*>(XMemVirtualAlloc(nullptr, UINT64{16} << 30, 0x20402000, 0x21, PAGE_READWRITE));
    ULONG_PTR count = 2;
    std::array<ULONG_PTR, 2> pages{};
    if (!title || !XMemAllocatePhysicalPages(0x20400000, &count, pages.data()) || count != pages.size() ||
        XMemMapPhysicalPages(title, count, pages.data()) != title) return 2;
    *title = staged;
    title[xmem_page_bytes / sizeof(Word)] = 0xaa5533c0c0bb4400;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = xmem_page_bytes * pages.size();
    desc.Height = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_HEAP_PROPERTIES readback_heap{D3D12_HEAP_TYPE_READBACK};
    ComPtr<ID3D12Resource> backing, result;
    if (FAILED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&backing)))) return 3;
    const UINT64 backing_bytes = desc.Width;
    desc.Width = sizeof(Word);
    if (FAILED(device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&result)))) return 3;

    const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_COPY};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> consumer;
    ComPtr<ID3D12Fence> arrived, gate, completed;
    if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&consumer))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&arrived))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completed)))) return 4;
    consumer->CopyBufferRegion(result.Get(), 0, backing.Get(), 0, sizeof(Word));
    if (FAILED(consumer->Close())) return 4;

    LinearBuffers buffers;
    const std::unordered_set<ID3D12Resource*> selected{backing.Get()};
    LinearBuffers::GateSnapshot proof;
    X2wLinearBufferInfo info{};
    if (buffers.adopt(device.Get(), backing.Get(), title, backing_bytes, nullptr, 0, sizeof(Word)) != S_OK ||
        !buffers.before_submit(queue.Get(), selected, {}, nullptr, true, &proof) ||
        proof.single_source() != backing.Get() || !buffers.gate_snapshot_matches(proof) ||
        !buffers.info(backing.Get(), &info) || info.bytes_copied != refresh_page_bytes) return 5;

    // Use the same native fence order as a submitted list-memory gate. Wait
    // for the prefix so the consumer is parked before registering another view.
    {
        auto order = buffers.queue_order(queue.Get(), false);
        if (FAILED(queue->Signal(arrived.Get(), 1)) || FAILED(queue->Wait(gate.Get(), 1))) return 6;
        buffers.note_runtime_gate(queue.Get(), gate.Get());
        ID3D12CommandList* command = consumer.Get();
        queue->ExecuteCommandLists(1, &command);
        buffers.after_submit(queue.Get());
    }
    const bool armed = SUCCEEDED(queue->Signal(completed.Get(), 1)) &&
        eventually([&] { return arrived->GetCompletedValue() == 1; }) && completed->GetCompletedValue() == 0;
    // Adoption is the operation performed when another recording registers
    // a view. Its page is added without executing another submission.
    const bool expanded = armed && buffers.adopt(device.Get(), backing.Get(), title, backing_bytes, nullptr,
                                                  xmem_page_bytes, sizeof(Word)) == S_OK;
    *title = repaired;
    const auto repair = expanded ? buffers.repair_gate_snapshot(proof, queue.Get(), gate.Get()) :
        LinearBuffers::GateRepair::failed;
    if (FAILED(gate->Signal(1)) || !eventually([&] { return completed->GetCompletedValue() == 1; })) return 6;
    if (!armed || !expanded) return 7;

    const D3D12_RANGE observed_range{0, sizeof(Word)}, no_write{0, 0};
    void* mapped = nullptr;
    if (FAILED(result->Map(0, &observed_range, &mapped)) || !mapped) return 9;
    const Word observed = *static_cast<const Word*>(mapped);
    result->Unmap(0, &no_write);
    if (repair != LinearBuffers::GateRepair::complete || !buffers.info(backing.Get(), &info) ||
        info.bytes_copied != 2 * refresh_page_bytes || observed != repaired) {
        std::printf("late repair result=%d bytes=%llu readback=0x%llx expected=0x%llx\n",
                    static_cast<int>(repair), info.bytes_copied, observed, repaired);
        return 8;
    }
    std::puts("parked GPU consumer read the repaired word after an unrelated read page was registered");
    return 0;
}

int main(int argc, char** argv)
{
    if (!compare_checks() || !timestamp_checks()) return 1;
    if (argc == 1) return 0;

    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))))
        return 77;
    if (argc == 3 && std::strcmp(argv[2], "late-refresh-window-growth") == 0)
        return check_window_growth(adapter.Get());
    std::array<unsigned char, 64> parameters{};
    void* device = nullptr;
    if (FAILED(D3D12XboxCreateDevice(adapter.Get(), parameters.data(), __uuidof(ID3D12Device), &device))) return 2;

    const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_COMPUTE};
    const UINT list_desc[] = {D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, 0, 0};
    void* consumer_queue = nullptr;
    void* producer_queue = nullptr;
    void* consumer_allocator = nullptr;
    void* producer_allocator = nullptr;
    void* consumer = nullptr;
    void* producer = nullptr;
    void* hold = nullptr;
    void* consumer_done = nullptr;
    void* producer_done = nullptr;
    const auto make_queue = [&](void*& out) {
        return ok(invoke(device, 8, arg(&queue_desc), arg(&__uuidof(ID3D12CommandQueue)), arg(&out)));
    };
    const auto make_recording = [&](void*& allocator, void*& list) {
        return ok(invoke(device, 9, list_desc[0], arg(&__uuidof(ID3D12CommandAllocator)), arg(&allocator))) &&
            ok(invoke(device, 73, arg(list_desc), arg(allocator), 0, arg(&__uuidof(ID3D12GraphicsCommandList)), arg(&list))) &&
            ok(invoke(list, 139, arg(allocator)));
    };
    const auto make_fence = [&](void*& out) {
        return ok(invoke(device, 36, 0, 0, arg(&__uuidof(ID3D12Fence)), arg(&out)));
    };
    if (argc == 3 && std::strcmp(argv[2], "remove-fence") == 0) {
        ComPtr<ID3D12Device5> desktop;
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&desktop)))) return 77;
        if (!make_queue(consumer_queue) || !make_fence(hold) || !make_fence(consumer_done)) return 3;
        if (!ok(invoke(consumer_queue, 17, arg(hold), 1)) ||
            !ok(invoke(consumer_queue, 16, arg(consumer_done), 5)) || invoke(consumer_done, 8) != 0) return 4;
        desktop->RemoveDevice();
        if (!eventually([&] { return invoke(consumer_done, 8) != 0; }) ||
            invoke(consumer_done, 8) != UINT64_MAX) return 5;
        return 0;
    }
    if (!make_queue(consumer_queue) || !make_queue(producer_queue) ||
        !make_recording(consumer_allocator, consumer) || !make_recording(producer_allocator, producer) ||
        !make_fence(hold) || !make_fence(consumer_done) || !make_fence(producer_done)) return 3;

    struct alignas(8) { volatile LONG marker = 0; volatile LONG guard = 0x55aa55aa; } word;
    alignas(8) volatile LONG64 wide = 0;
    constexpr Word reference = 0x1234567855aa0000;
    constexpr unsigned at_least = static_cast<unsigned>(MemoryComparison::greater_equal);

    // A is submitted while its marker is still clear. B starts on a second
    // queue behind a real GPU fence, so its CPU-visible writes cannot run
    // just because both title submissions have returned.
    if (!ok(invoke(consumer, list_wait32_slot, arg(&word.marker), at_least, 42)) ||
        !ok(invoke(consumer, list_wait64_slot, arg(&wide), at_least, reference)) ||
        !ok(invoke(consumer, 9)) ||
        !ok(invoke(producer, list_write32_slot, arg(&word.marker), 42, 0, 0)) ||
        !ok(invoke(producer, list_write64_slot, arg(&wide), reference, 0, 0)) ||
        !ok(invoke(producer, 9)) ||
        !ok(invoke(producer_queue, 17, arg(hold), 1))) return 4;
    submit(consumer_queue, consumer);
    if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 1))) return 5;
    submit(producer_queue, producer);
    if (!ok(invoke(producer_queue, 16, arg(producer_done), 1))) return 6;
    Sleep(100);
    if (invoke(consumer_done, 8) || invoke(producer_done, 8) || word.marker || wide) return 7;

    // Reset the submitted consumer while the native queue is parked. The
    // pending gates retain the old recording's marker values.
    if (!ok(invoke(consumer_allocator, 8)) || !ok(invoke(consumer, 139, arg(consumer_allocator))) ||
        !ok(invoke(consumer, 9)) || !ok(invoke(hold, 10, 1))) return 8;
    if (!eventually([&] { return invoke(consumer_done, 8) == 1 && invoke(producer_done, 8) == 1; })) return 9;
    if (word.marker != 42 || word.guard != 0x55aa55aa || static_cast<Word>(wide) != reference) return 10;

    // The closed producer is still submittable after its allocator is reset.
    if (!ok(invoke(producer_allocator, 8))) return 11;
    InterlockedExchange(&word.marker, 0);
    InterlockedExchange64(&wide, 0);
    submit(producer_queue, producer);
    if (!ok(invoke(producer_queue, 16, arg(producer_done), 2)) ||
        !eventually([&] { return invoke(producer_done, 8) == 2; })) return 12;
    if (word.marker != 42 || word.guard != 0x55aa55aa || static_cast<Word>(wide) != reference) return 13;

    if (!ok(invoke(consumer, 139, arg(consumer_allocator))) ||
        static_cast<HRESULT>(invoke(consumer, list_wait32_slot, arg(&word.marker), 8, 42)) != E_INVALIDARG ||
        !ok(invoke(consumer, 9))) return 14;
    submit(consumer_queue, consumer);
    if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 2)) ||
        !eventually([&] { return invoke(consumer_done, 8) == 2 && x2w_d3d12_list_memory_idle(); })) return 15;

    if (!ok(invoke(consumer, 139, arg(consumer_allocator))) ||
        static_cast<HRESULT>(invoke(consumer, list_wait32_slot, arg(&word.marker),
            static_cast<unsigned>(MemoryComparison::never), 100)) != E_NOTIMPL ||
        !ok(invoke(consumer, 9))) return 17;
    submit(consumer_queue, consumer);
    if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 3)) ||
        !eventually([&] { return invoke(consumer_done, 8) == 3 && x2w_d3d12_list_memory_idle(); })) return 18;

    // A write already behind its own queue's wait cannot be the value that
    // releases that wait. A supported CPU store still releases both packets
    // in their original order.
    if (!ok(invoke(consumer, 139, arg(consumer_allocator))) ||
        !ok(invoke(consumer, list_wait32_slot, arg(&word.marker), at_least, 800)) ||
        !ok(invoke(consumer, 9)) || !ok(invoke(producer, 139, arg(producer_allocator))) ||
        !ok(invoke(producer, list_write32_slot, arg(&word.marker), 900, 0, 0)) || !ok(invoke(producer, 9)))
        return 19;
    submit(consumer_queue, consumer);
    submit(consumer_queue, producer);
    if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 4))) return 20;
    Sleep(50);
    if (word.marker != 42 || invoke(consumer_done, 8) != 3) return 21;
    InterlockedExchange(&word.marker, 800);
    if (!eventually([&] { return invoke(consumer_done, 8) == 4 && x2w_d3d12_list_memory_idle(); }) ||
        word.marker != 900) return 22;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = 8;
    buffer.Height = 1;
    buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto make_buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, void*& out) {
        const D3D12_HEAP_PROPERTIES heap{type};
        return ok(invoke(device, 76, arg(&heap), 0, arg(&buffer), state, 0, arg(&__uuidof(ID3D12Resource)), arg(&out)));
    };
    void* upload = nullptr;
    void* readback = nullptr;
    Word* memory = nullptr;
    constexpr Word payload = 0x87654bbacda12345;
    if (!make_buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !make_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        !ok(invoke(upload, 8, 0, 0, arg(&memory))) || !memory) return 23;
    *memory = payload;
    invoke(upload, 9);

    alignas(8) volatile LONG64 gpu_before = 0, gpu_after = 0, system = 0, unknown = 1234;
    if (!ok(invoke(producer, 139, arg(producer_allocator))) ||
        !ok(invoke(producer, list_write64_slot, arg(&gpu_before), 0, 0, 1)) ||
        static_cast<HRESULT>(invoke(producer, list_write64_slot, arg(&unknown), 78, 0, 3)) != E_NOTIMPL) return 24;
    invoke(producer, 15, arg(readback), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(producer, list_write64_slot, arg(&gpu_after), 0, 0, 1)) ||
        !ok(invoke(producer, list_write64_slot, arg(&system), 0, 0, 2)) ||
        !ok(invoke(producer, 9)) || !ok(invoke(producer_queue, 17, arg(hold), 2))) return 25;
    LARGE_INTEGER qpc_before{}, qpc_after{}, qpc_frequency{};
    QueryPerformanceCounter(&qpc_before);
    QueryPerformanceFrequency(&qpc_frequency);
    submit(producer_queue, producer);
    if (!ok(invoke(producer_queue, 16, arg(producer_done), 3))) return 26;
    Sleep(50);
    if (gpu_before || gpu_after || system || unknown != 1234 || invoke(producer_done, 8) != 2) return 27;
    if (!ok(invoke(hold, 10, 2)) || !eventually([&] { return invoke(producer_done, 8) == 3; })) return 28;
    QueryPerformanceCounter(&qpc_after);
    if (!gpu_before || gpu_after < gpu_before || unknown != 1234 || !system ||
        system < qpc_before.QuadPart - qpc_frequency.QuadPart / 10 ||
        system > qpc_after.QuadPart + qpc_frequency.QuadPart / 10) return 29;
    memory = nullptr;
    if (!ok(invoke(readback, 8, 0, 0, arg(&memory))) || !memory || *memory != payload) return 30;
    invoke(readback, 9);
    if (!eventually([] { return x2w_d3d12_list_memory_idle(); })) return 31;

    // A copies, writes, waits, then copies again. B, submitted first, is
    // waiting for A's prefix and is the only writer of A's continuation gate.
    // The extra queue Wait holds B so we can observe A's prefix separately.
    alignas(8) volatile LONG64 prefix = 0, resume = 0;
    void* first = nullptr;
    void* second = nullptr;
    void* other = nullptr;
    const auto read = [](void* resource) -> Word {
        Word* contents = nullptr;
        if (!ok(invoke(resource, 8, 0, 0, arg(&contents))) || !contents) return UINT64_MAX;
        const auto value = *contents;
        invoke(resource, 9);
        return value;
    };
    if (!make_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, first) ||
        !make_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, second) ||
        !make_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, other) ||
        !ok(invoke(consumer, 139, arg(consumer_allocator))) ||
        !ok(invoke(producer, 139, arg(producer_allocator)))) return 32;
    invoke(consumer, 15, arg(first), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(consumer, list_write64_slot, arg(&prefix), 777, 0, 0)) ||
        !ok(invoke(consumer, list_wait64_slot, arg(&resume), at_least, 888))) return 33;
    invoke(consumer, 15, arg(second), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(consumer, 9)) ||
        !ok(invoke(producer, list_wait64_slot, arg(&prefix), at_least, 777))) return 34;
    invoke(producer, 15, arg(other), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(producer, list_write64_slot, arg(&resume), 888, 0, 0)) ||
        !ok(invoke(producer, 9)) || !ok(invoke(producer_queue, 17, arg(hold), 3))) return 35;
    submit(producer_queue, producer);
    if (!ok(invoke(producer_queue, 16, arg(producer_done), 4))) return 36;
    submit(consumer_queue, consumer);
    if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 5)) || !eventually([&] { return prefix == 777; })) return 37;
    if (read(first) != payload || resume || invoke(consumer_done, 8) != 4 || invoke(producer_done, 8) != 3) return 38;
    if (!ok(invoke(hold, 10, 3)) ||
        !eventually([&] { return invoke(consumer_done, 8) == 5 && invoke(producer_done, 8) == 4; }) ||
        resume != 888 || read(second) != payload || read(other) != payload) return 39;

    // The second ordering isolates a wait after work, with no nearby value
    // write to cause the cut. A separate, completed prefix root is checked
    // by the cross-queue fixture above.
    void* only_prefix = nullptr;
    void* only_tail = nullptr;
    if (!make_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, only_prefix) ||
        !make_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, only_tail) ||
        !ok(invoke(consumer, 139, arg(consumer_allocator)))) return 40;
    invoke(consumer, 15, arg(only_prefix), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(consumer, list_wait64_slot, arg(&resume), at_least, 999))) return 41;
    invoke(consumer, 15, arg(only_tail), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(consumer, 9))) return 42;
    submit(consumer_queue, consumer);
    if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 6))) return 43;
    Sleep(50);
    if (invoke(consumer_done, 8) != 5) return 44;
    InterlockedExchange64(&resume, 999);
    if (!eventually([&] { return invoke(consumer_done, 8) == 6 && x2w_d3d12_list_memory_idle(); }) ||
        read(only_prefix) != payload || read(only_tail) != payload) return 45;

    constexpr Word changed = 0xaa5533c0c0bb4400;
    if (!ok(invoke(upload, 8, 0, 0, arg(&memory))) || !memory ||
        !ok(invoke(consumer, 139, arg(consumer_allocator)))) return 46;
    *memory = changed;
    invoke(upload, 9);
    invoke(consumer, 15, arg(only_prefix), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(consumer, list_write64_slot, arg(&prefix), 1010, 0, 0))) return 47;
    invoke(consumer, 15, arg(only_tail), 0, arg(upload), 0, sizeof(Word));
    if (!ok(invoke(consumer, 9))) return 48;
    submit(consumer_queue, consumer);
    if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 7)) ||
        !eventually([&] { return invoke(consumer_done, 8) == 7 && x2w_d3d12_list_memory_idle(); }) ||
        prefix != 1010 || read(only_prefix) != changed || read(only_tail) != changed) return 49;

    if (argc > 2) {
        constexpr Word placed_bytes = 65536;
        void* placed = nullptr;
        auto* title = static_cast<Word*>(XMemVirtualAlloc(nullptr, UINT64{16} << 30, 0x20402000, 0x21, PAGE_READWRITE));
        ULONG_PTR count = 2;
        std::array<ULONG_PTR, 2> pages{};
        if (!title || !XMemAllocatePhysicalPages(0x20400000, &count, pages.data()) || count != pages.size() ||
            XMemMapPhysicalPages(title, 1, pages.data()) != title) return 60;
        auto desc = buffer;
        desc.Width = placed_bytes;
        X2wLinearBufferInfo info{};
        if (!title || !ok(invoke(device, 133, arg(title), arg(&desc), D3D12_RESOURCE_STATE_COMMON, 0,
            arg(&__uuidof(ID3D12Resource)), arg(&placed))) || !x2w_d3d12_linear_buffer_info(placed, &info) ||
            info.path != 2 || !info.backing || !ok(invoke(consumer, 139, arg(consumer_allocator)))) return 50;
        const auto original_refreshes = info.refreshes;
        alignas(8) volatile LONG64 ready = 11, pending = 0;
        if (!ok(invoke(consumer, list_wait64_slot, arg(&ready), at_least, 11)) ||
            !ok(invoke(consumer, list_wait64_slot, arg(&pending), at_least, 22))) return 51;
        invoke(consumer, 15, arg(only_tail), 0, arg(info.backing), 0, sizeof(Word));
        if (!ok(invoke(consumer, 9))) return 52;
        *title = payload;
        submit(consumer_queue, consumer);
        if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 8)) ||
            !eventually([&] { return invoke(consumer_done, 8) == 8; }) || read(only_tail) != changed ||
            !x2w_d3d12_linear_buffer_info(placed, &info) || info.refreshes != original_refreshes) return 53;

        constexpr Word final_value = 0xbe4567ee1234fabc;
        *title = final_value;
        InterlockedExchange64(&pending, 22);
        submit(consumer_queue, consumer);
        if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 9)) ||
            !eventually([&] { return invoke(consumer_done, 8) == 9 && x2w_d3d12_list_memory_idle(); }) ||
            read(only_tail) != final_value || !x2w_d3d12_linear_buffer_info(placed, &info) ||
            info.refreshes <= original_refreshes) return 54;

        // A 32-bit write in an earlier fragment can invalidate a currently
        // satisfied 64-bit wait. It must keep this refresh from staging.
        const auto landed_refreshes = info.refreshes;
        if (!ok(invoke(consumer, 139, arg(consumer_allocator))) ||
            !ok(invoke(consumer, list_write32_slot, arg(&pending), 0, 0, 0)) ||
            !ok(invoke(consumer, list_wait64_slot, arg(&pending), at_least, 22))) return 55;
        invoke(consumer, 15, arg(only_tail), 0, arg(info.backing), 0, sizeof(Word));
        if (!ok(invoke(consumer, 9))) return 56;
        *title = changed;
        submit(consumer_queue, consumer);
        if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 10)) ||
            !eventually([&] { return invoke(consumer_done, 8) == 10; }) || read(only_tail) != final_value ||
            !x2w_d3d12_linear_buffer_info(placed, &info) || info.refreshes != landed_refreshes) return 57;

        // The previous submission can publish a newer, still-satisfying wait
        // value and, independently, the source bytes the next list will copy.
        // Hold its native position. The next submit must leave the result alone
        // until the previous submission publishes and a fresh snapshot is taken.
        alignas(8) volatile LONG64 phase = 2;
        *title = final_value;
        const auto same_queue_publication = [&](void* result, Word expected, UINT64 hold_value,
                                                UINT64 fence_value, bool write_source) {
            InterlockedExchange64(&phase, 2);
            if (!ok(invoke(producer, 139, arg(producer_allocator))) ||
                (write_source && !ok(invoke(producer, list_write64_slot, arg(title), expected, 0, 0))) ||
                !ok(invoke(producer, list_write64_slot, arg(&phase), 3, 0, 0)) || !ok(invoke(producer, 9)) ||
                !ok(invoke(consumer, 139, arg(consumer_allocator))) ||
                !ok(invoke(consumer, list_wait64_slot, arg(&phase), at_least, 2))) return false;
            invoke(consumer, 15, arg(result), 0, arg(info.backing), 0, sizeof(Word));
            if (!ok(invoke(consumer, 9)) || !ok(invoke(consumer_queue, 17, arg(hold), hold_value))) return false;
            submit(consumer_queue, producer);
            submit(consumer_queue, consumer);
            if (!ok(invoke(consumer_queue, 16, arg(consumer_done), fence_value)) ||
                !ok(invoke(hold, 10, hold_value)) ||
                !eventually([&] { return invoke(consumer_done, 8) == fence_value && x2w_d3d12_list_memory_idle(); }) ||
                phase != 3 || *title != expected || read(result) != payload) return false;
            submit(consumer_queue, consumer);
            return ok(invoke(consumer_queue, 16, arg(consumer_done), fence_value + 1)) &&
                eventually([&] { return invoke(consumer_done, 8) == fence_value + 1 && x2w_d3d12_list_memory_idle(); }) &&
                read(result) == expected;
        };
        if (!same_queue_publication(first, final_value, 4, 11, false)) return 58;
        if (!same_queue_publication(other, changed, 5, 13, true)) return 59;
        std::puts("guarded CPU refresh waited for earlier publication of both the comparison word and staged source");

        const bool stale = std::strcmp(argv[2], "stale-guard") == 0;
        const bool remap = std::strcmp(argv[2], "remap-guard") == 0;
        const bool prefix_before_refresh = std::strcmp(argv[2], "late-refresh-prefix") == 0;
        const bool readvance = std::strcmp(argv[2], "late-refresh-readvance") == 0;
        const bool rewrite = std::strcmp(argv[2], "late-refresh-rewrite") == 0;
        const bool late_refresh = prefix_before_refresh || std::strcmp(argv[2], "late-refresh") == 0;
        ComPtr<ID3D12Device> desktop;
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&desktop)))) return 77;
        InterlockedExchange64(&phase, 4);
        const Word staged_value = prefix_before_refresh ? 0xc9876598431020ae : final_value;
        *title = staged_value;
        if (!ok(invoke(consumer, 139, arg(consumer_allocator)))) return 61;
        if (prefix_before_refresh)
            invoke(consumer, 15, arg(first), 0, arg(info.backing), 0, sizeof(Word));
        if (!ok(invoke(consumer, list_wait64_slot, arg(&phase), at_least, 4))) return 61;
        invoke(consumer, 15, arg(other), 0, arg(info.backing), 0, sizeof(Word));
        if (!ok(invoke(consumer, 9)) || !ok(invoke(consumer_queue, 17, arg(hold), 6))) return 62;
        submit(consumer_queue, consumer);
        if (!ok(invoke(consumer_queue, 16, arg(consumer_done), 15)) || read(other) != changed) {
            invoke(hold, 10, 6);
            return 63;
        }
        if (readvance || rewrite) {
            constexpr unsigned after_copy = LinearBuffers::pause_after_execute;
            constexpr Word newest = 0x4ae85340f76b011d;
            HANDLE reached = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE resume_copy = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            // The submit-time refresh is already queued. Pause the first repair
            // after its COPY was enqueued, while the consumer still waits.
            const bool armed = reached && resume_copy && x2w_d3d12_linear_buffer_test_pause(after_copy, reached, resume_copy);
            *title = payload;
            InterlockedExchange64(&phase, 5);
            const bool released = ok(invoke(hold, 10, 6));
            const bool parked = armed && released && WaitForSingleObject(reached, 5000) == WAIT_OBJECT_0;
            if (parked) {
                *title = newest;
                if (readvance) InterlockedExchange64(&phase, 6);
            }
            if (resume_copy) SetEvent(resume_copy);
            if (armed) x2w_d3d12_linear_buffer_test_pause(after_copy, nullptr, nullptr);
            const bool idle = !armed || eventually([] { return x2w_d3d12_list_memory_idle(); });
            // A worker that has not exited can still hold the event handles.
            if (idle) {
                if (reached) CloseHandle(reached);
                if (resume_copy) CloseHandle(resume_copy);
            }
            if (!parked || !idle || !eventually([&] { return invoke(consumer_done, 8) == 15; }) ||
                FAILED(desktop->GetDeviceRemovedReason())) {
                std::printf("second source write: pause reached=%d, worker idle=%d\n", parked, idle);
                return 68;
            }
            const Word observed = read(other);
            if (observed != newest) {
                std::printf("second source write: readback=0x%llx expected=0x%llx\n", observed, newest);
                return 69;
            }
            std::puts("the parked consumer read the second value published during late repair");
            return 0;
        }
        if (stale || late_refresh) *title = payload;
        if (remap) {
            if (XMemMapPhysicalPages(title, 1, nullptr) != title || XMemMapPhysicalPages(title, 1, &pages[1]) != title)
                return 64;
            *title = final_value;
        }
        InterlockedExchange64(&phase, 5);
        if (!ok(invoke(hold, 10, 6))) return 65;
        if (stale || remap) {
            if (!eventually([&] { return FAILED(desktop->GetDeviceRemovedReason()); })) return 66;
            std::puts(stale ? "advanced wait refused changed source bytes" : "advanced wait refused a remapped source with identical bytes");
        } else {
            const auto expected = late_refresh ? payload : final_value;
            if (!eventually([&] { return invoke(consumer_done, 8) == 15 && x2w_d3d12_list_memory_idle(); }) ||
                read(other) != expected || FAILED(desktop->GetDeviceRemovedReason()) ||
                (prefix_before_refresh && read(first) != staged_value)) return 67;
            std::puts(late_refresh ? "advanced wait refreshed changed source bytes before the consumer copy" :
                "advanced wait accepted identical selected bytes from the same physical mapping");
        }
    }
    std::puts("literal and timestamp writes, ordered list fragments, cross-queue prefix progress and worker exit");
    return 0;
}
