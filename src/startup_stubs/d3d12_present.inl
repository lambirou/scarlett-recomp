// Experimental (docs/startup-runtime.md): shows the presented surface in the title's window.
// Included inside d3d12_xs_device.cpp's anonymous namespace, before queue_present.
//
// A flip-model swap chain on the title window, created on the queue the title presents with; each
// present draws its planes into the back buffer, bottom to top, with the plane compositor
// (plane_compositor.h: one full-window triangle a plane; a surface is usually larger than the
// window), and flips. Plane 0 alone for a one-plane present; every selected plane otherwise. The
// compositor capacity is fixed on the first present so a later multi-plane present can still draw
// every plane. Diagnostics go to the window title, because GDI drawing does not mix with a
// flip-model swap chain.

constexpr UINT window_planes = x2w_startup::window_present_max_planes;
constexpr UINT window_buffers = 2;

struct WindowPresentSlot {
    ID3D12Resource* buffer = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    x2w_startup::ComPtr<ID3D12Fence> incoming;
    std::array<x2w_startup::ComPtr<ID3D12Resource>, window_planes> surfaces;
    UINT64 submitted = 0;
    x2w_startup::ComPtr<ID3D12Resource> readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT capture_layout{};
    UINT64 capture_bytes = 0;
    LONG capture_frame = 0;
    wchar_t capture_path[MAX_PATH]{};
};

struct WindowPresenter {
    std::mutex mutex;
    IDXGISwapChain3* chain = nullptr;
    x2w_startup::ComPtr<ID3D12CommandQueue> queue;
    ID3D12DescriptorHeap* targets = nullptr;
    WindowPresentSlot slots[window_buffers];
    x2w_startup::PlaneCompositor compositor;  // shaders, pipelines and plane views
    ID3D12Fence* fence = nullptr;
    HANDLE reached = nullptr;
    UINT64 submitted = 0;
    UINT width = 0, height = 0;
    bool failed = false;
};
WindowPresenter window_presenter;
LONG window_presents;

// The output window belongs to this layer and has its own thread and message loop; the title's
// window is left alone (a swap chain on it made the title stop at one of its own fatal checks).
// With X2W_HIDE_TITLE_WINDOW=1, a timer on this thread hides the title's own window while frames
// are shown here (x2w_startup::TitleWindowHider, docs/startup-runtime.md#switches).
HWND output_handle;
LONG last_frame_shown;  // whether the latest present reached this window (set by queue_present)
x2w_startup::TitleWindowHider title_hider;  // used on the output window's thread only
DWORD WINAPI output_window_thread(void* ready)
{
    WNDCLASSW cls{};
    cls.lpfnWndProc = [](HWND window, UINT message, WPARAM w, LPARAM l) -> LRESULT {
        if (message == WM_CLOSE) {
            ShowWindow(window, SW_MINIMIZE);
            return 0;
        }
        if (message == WM_TIMER && w == x2w_startup::hide_title_timer) {
            bool refused = false;
            const int changed = title_hider.step(window, InterlockedCompareExchange(&window_presents, 0, 0),
                                                 InterlockedCompareExchange(&last_frame_shown, 0, 0), &refused);
            // These flags are shared by every output window, so each line is logged once per process,
            // not once per window. That is fine while there is one output window.
            static bool told_refused, told_hidden, told_shown;
            if (refused && !told_refused) {
                told_refused = true;  // keyboard input reaches the title only while this process is in front
                log("x2w-present the output window could not take the foreground from the title's window");
            }
            if (changed > 0 && !told_hidden) {
                told_hidden = true;
                log("x2w-present X2W_HIDE_TITLE_WINDOW: hid %d title window(s)", changed);
            }
            if (changed < 0 && !told_shown) {
                told_shown = true;
                log("x2w-present X2W_HIDE_TITLE_WINDOW: frames no longer shown, %d title window(s) shown again", -changed);
            }
            return 0;
        }
        return DefWindowProcW(window, message, w, l);
    };
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = x2w_startup::presenter_class;
    cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassW(&cls);
    RECT area{0, 0, 1600, 900};
    AdjustWindowRect(&area, WS_OVERLAPPEDWINDOW, FALSE);
    wchar_t title[80];  // 22 fixed characters and the revision (at most 46)
    swprintf(title, 80, L"scarlett2windows %ls - output", x2w_build_rev_w);
    output_handle = CreateWindowExW(0, cls.lpszClassName, title, WS_OVERLAPPEDWINDOW, 60, 60,
                                    area.right - area.left, area.bottom - area.top, nullptr, nullptr, cls.hInstance, nullptr);
    if (output_handle) ShowWindow(output_handle, SW_SHOWNOACTIVATE);
    if (output_handle) x2w_startup::TitleWindowHider::start(output_handle);
    SetEvent(static_cast<HANDLE>(ready));
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return 0;
}
HWND output_window()
{
    static bool started = false;
    if (!started) {
        started = true;
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (HANDLE thread = CreateThread(nullptr, 0, output_window_thread, ready, 0, nullptr)) {
            WaitForSingleObject(ready, 5000);
            CloseHandle(thread);
        }
        CloseHandle(ready);
    }
    return output_handle;
}

bool create_window_presenter(ID3D12CommandQueue* queue, HWND window, UINT plane_capacity)
{
    WindowPresenter& p = window_presenter;
    ID3D12Device* device = device_of(the_device);
    RECT client{};
    GetClientRect(window, &client);
    p.width = client.right > 0 ? client.right : 1280;
    p.height = client.bottom > 0 ? client.bottom : 720;
    IDXGIFactory4* factory = nullptr;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    IDXGISwapChain1* chain1 = nullptr;
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = p.width;
        desc.Height = p.height;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = window_buffers;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        hr = factory->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, &chain1);
        if (SUCCEEDED(hr)) factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
    }
    if (SUCCEEDED(hr)) {
        hr = chain1->QueryInterface(IID_PPV_ARGS(&p.chain));
        if (FAILED(hr)) log("x2w-present swap chain QueryInterface failed 0x%08lx", static_cast<unsigned long>(hr));
    }
    if (chain1) chain1->Release();
    if (factory) factory->Release();
    const D3D12_DESCRIPTOR_HEAP_DESC target_heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, window_buffers, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (SUCCEEDED(hr)) {
        hr = device->CreateDescriptorHeap(&target_heap, IID_PPV_ARGS(&p.targets));
        if (FAILED(hr)) log("x2w-present CreateDescriptorHeap(RTV) failed 0x%08lx", static_cast<unsigned long>(hr));
    }
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; SUCCEEDED(hr) && i < window_buffers; ++i) {
        auto& slot = p.slots[i];
        hr = p.chain->GetBuffer(i, IID_PPV_ARGS(&slot.buffer));
        if (FAILED(hr)) log("x2w-present GetBuffer(%u) failed 0x%08lx", i, static_cast<unsigned long>(hr));
        if (SUCCEEDED(hr))
            device->CreateRenderTargetView(slot.buffer, nullptr, {p.targets->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{i} * step});
        if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
        if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator, nullptr, IID_PPV_ARGS(&slot.list));
        if (SUCCEEDED(hr)) dred_name_list(slot.list);
        if (SUCCEEDED(hr)) hr = slot.list->Close();
    }
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence));
    if (SUCCEEDED(hr)) {
        p.reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!p.reached) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (SUCCEEDED(hr)) {
        hr = p.compositor.create(device, DXGI_FORMAT_R8G8B8A8_UNORM, plane_capacity, window_buffers);
        if (FAILED(hr) && plane_capacity > 1) {
            // A missing blend pipeline must not disable the whole output window. A one-plane
            // present only needs the opaque pipeline, so retry with that capacity.
            log("x2w-present compositor capacity %u failed 0x%08lx; retrying with one plane",
                plane_capacity, static_cast<unsigned long>(hr));
            hr = p.compositor.create(device, DXGI_FORMAT_R8G8B8A8_UNORM, 1, window_buffers);
        }
    }
    if (SUCCEEDED(hr)) p.queue = x2w_startup::ComPtr<ID3D12CommandQueue>(queue);
    log("x2w-present window swap chain %ux%u -> 0x%08lx slots=%u queue=%p",
        p.width, p.height, static_cast<unsigned long>(hr), window_buffers, queue);
    check_device("window presenter", 0);
    return SUCCEEDED(hr);
}

bool record_window_capture(ID3D12Device* device, WindowPresentSlot& slot, LONG frame)
{
    static wchar_t directory[MAX_PATH];
    static const DWORD length = GetEnvironmentVariableW(L"X2W_D3D12_DUMP_COMPOSITE", directory, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    // The presenter lock covers the capture ring. Keep a sample when presents
    // are too slow to reach the next 30-frame boundary in a few seconds.
    static ULONGLONG last_capture_tick;
    static unsigned capture_sequence;
    const ULONGLONG now = GetTickCount64();
    if (frame % 30 != 0 && now - last_capture_tick < 2000) return false;
    if (swprintf(slot.capture_path, MAX_PATH, L"%ls\\composite-%02u.bmp", directory, capture_sequence % 32) <= 0)
        return false;
    if (!slot.readback) {
        const auto desc = slot.buffer->GetDesc();
        device->GetCopyableFootprints(&desc, 0, 1, 0, &slot.capture_layout, nullptr, nullptr, &slot.capture_bytes);
        if (!slot.capture_bytes || slot.capture_bytes == ~UINT64{0}) return false;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, slot.capture_bytes, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.readback));
        if (FAILED(hr)) {
            static LONG failures;
            if (first_calls(failures, 4))
                log("x2w-present composite capture allocation failed 0x%08lx", static_cast<unsigned long>(hr));
            return false;
        }
        x2w_budget::committed(device, slot.readback.Get(), D3D12_HEAP_TYPE_READBACK);
    }
    D3D12_TEXTURE_COPY_LOCATION source{slot.buffer, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION destination{slot.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    destination.PlacedFootprint = slot.capture_layout;
    transition(slot.list, slot.buffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot.list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    last_capture_tick = now;
    ++capture_sequence;
    return true;
}

void retire_window_slots(WindowPresenter& p)
{
    const UINT64 completed = p.fence->GetCompletedValue();
    if (completed == ~UINT64{0}) return;
    for (auto& slot : p.slots) {
        if (!slot.submitted || completed < slot.submitted) continue;
        if (slot.capture_frame) {
            void* pixels = nullptr;
            const D3D12_RANGE range{0, static_cast<SIZE_T>(slot.capture_bytes)};
            bool saved = false;
            if (SUCCEEDED(slot.readback->Map(0, &range, &pixels))) {
                if (pixels) saved = write_present_bmp(slot.capture_path, slot.buffer->GetDesc(), slot.capture_layout, pixels, true);
                const D3D12_RANGE none{};
                slot.readback->Unmap(0, &none);
            }
            if (saved) {
                log("x2w-present composite frame=%ld path=%ls", slot.capture_frame, slot.capture_path);
                for (UINT plane = 0; plane < window_planes; ++plane) {
                    if (slot.surfaces[plane])
                        log("x2w-present captured source frame=%ld plane=%u resource=%p back_buffer=%p",
                            slot.capture_frame, plane, slot.surfaces[plane].Get(), slot.buffer);
                }
            } else {
                static LONG failures;
                if (first_calls(failures, 4)) log("x2w-present composite capture frame=%ld failed", slot.capture_frame);
            }
            slot.capture_frame = 0;
        }
        slot.surfaces = {};
        slot.submitted = 0;
    }
}

// Whether the window presenter can draw `surface` (present_view_format.h); logs the first refusals.
bool presentable_surface(ID3D12Resource* surface)
{
    if (!surface) return false;
    const D3D12_RESOURCE_DESC desc = surface->GetDesc();
    if (x2w_startup::present_surface_supported(desc)) return true;
    static LONG refused;
    if (first_calls(refused, 4))
        log("x2w-present surface dim=%d samples=%u flags=0x%x format=%d not supported (present_view_format.h)",
            desc.Dimension, desc.SampleDesc.Count, desc.Flags, desc.Format);
    return false;
}

// Composites the steps of a present (present_planes.h composite_steps) into the window and flips.
// plane_surfaces[step.plane] is that plane's surface (resting in COMMON and presentable), or null to
// leave it out. plane_capacity is fixed for the window presenter's lifetime: pass the largest present
// it can draw, not this present's step count. Returns false if not shown.
bool present_to_window(ID3D12CommandQueue* queue, const x2w_startup::PlaneStep* steps, unsigned count,
                       ID3D12Resource* const* plane_surfaces, UINT plane_capacity, LONG frame)
{
    X2W_ZONE("window present");
    WindowPresenter& p = window_presenter;
    const std::lock_guard lock(p.mutex);
    if (p.failed || !queue || !steps || !count || !plane_surfaces) {
        static LONG fail_log;
        if (first_calls(fail_log, 4))
            log("x2w-present present_to_window refused: failed=%d queue=%p steps=%p count=%u surfaces=%p",
                p.failed ? 1 : 0, static_cast<void*>(queue), static_cast<const void*>(steps), count, static_cast<const void*>(plane_surfaces));
        return false;
    }
    if (count > window_planes || std::any_of(steps, steps + count, [](const auto& step) {
            return step.plane >= window_planes;
        })) return false;
    HWND window = output_window();
    if (!window) return false;
    if (!p.chain && !create_window_presenter(queue, window, plane_capacity)) {
        p.failed = true;
        return false;
    }
    ID3D12Device* device = device_of(the_device);
    const UINT index = p.chain->GetCurrentBackBufferIndex();
    if (index >= window_buffers || p.submitted == ~UINT64{0} - 1) {
        p.failed = true;
        return false;
    }
    auto& slot = p.slots[index];
    const D3D12_CPU_DESCRIPTOR_HANDLE target{p.targets->GetCPUDescriptorHandleForHeapStart().ptr +
                                             SIZE_T{index} * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
    retire_window_slots(p);
    if (slot.submitted) {
        X2W_ZONE("window present wait for back buffer");
        const auto waited = x2w_startup::wait_for_fence(p.fence, slot.submitted, p.reached, device, [] {
            static LONG slow_waits;
            if (first_calls(slow_waits, 4)) log("x2w-present fence wait exceeded 2 seconds");
        });
        if (waited != x2w_startup::FenceWait::reached) {
            p.failed = true;
            return false;
        }
        retire_window_slots(p);
    }
    if (slot.submitted || FAILED(slot.allocator->Reset()) ||
        FAILED(slot.list->Reset(slot.allocator, p.compositor.initial_pipeline()))) {
        p.failed = true;
        return false;
    }
    transition(slot.list, slot.buffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const UINT drawn = p.compositor.record(device, slot.list, target, p.width, p.height, steps, count, plane_surfaces, index);
    if (!drawn) {
        slot.list->Close();
        return false;
    }
    const bool captured = record_window_capture(device, slot, frame);
    transition(slot.list, slot.buffer, captured ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(slot.list->Close())) {
        p.failed = true;
        return false;
    }
    const UINT64 next = p.submitted + 1;
    const bool cross_queue = queue != p.queue.Get();
    if (cross_queue) {
        // DXGI owns the swap buffers on p.queue. The submitting queue may have
        // written these planes, so order composition between its preceding and following work.
        HRESULT linked = S_OK;
        if (!slot.incoming) linked = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slot.incoming));
        if (SUCCEEDED(linked)) linked = queue->Signal(slot.incoming.Get(), next);
        if (SUCCEEDED(linked)) linked = p.queue->Wait(slot.incoming.Get(), next);
        if (FAILED(linked)) {
            log("x2w-present source queue handoff failed 0x%08lx", static_cast<unsigned long>(linked));
            p.failed = true;
            return false;
        }
    }
    for (unsigned i = 0, retained = 0; i < count && retained < drawn; ++i) {
        const unsigned plane = steps[i].plane;
        if (!plane_surfaces[plane]) continue;
        slot.surfaces[plane] = x2w_startup::ComPtr<ID3D12Resource>(plane_surfaces[plane]);
        ++retained;
    }
    ID3D12CommandList* lists[] = {slot.list};
    p.queue->ExecuteCommandLists(1, lists);
    const HRESULT hr = p.chain->Present(0, 0);
    // A failed signal leaves the submitted list without a completion marker: never reuse it.
    if (FAILED(p.queue->Signal(p.fence, next))) {
        p.failed = true;
        return false;
    }
    slot.submitted = p.submitted = next;
    if (captured && hr == S_OK) slot.capture_frame = frame;
    if (cross_queue && FAILED(queue->Wait(p.fence, next))) {
        log("x2w-present source queue completion wait failed");
        p.failed = true;
        return false;
    }
    static LONG failures;
    if (FAILED(hr) && first_calls(failures, 4)) log("x2w-present Present failed 0x%08lx", static_cast<unsigned long>(hr));
    check_device("window present", 0);
    if (SUCCEEDED(hr)) InterlockedIncrement(&window_presents);
    return SUCCEEDED(hr);
}
