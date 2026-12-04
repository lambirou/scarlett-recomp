#include "desktop_gpu.h"
#include "startup_stubs/stencil_plane_writeback.h"

#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
namespace writeback = x2w_startup::stencil_plane_writeback;

namespace {

constexpr UINT width = 259, height = 3;
constexpr UINT8 untouched_stencil = 0xa7;

void transition_stencil(ID3D12GraphicsCommandList* list, ID3D12Resource* depth,
                        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {depth, writeback::stencil_subresource, before, after};
    list->ResourceBarrier(1, &barrier);
}

struct Writer {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
};

Writer create_writer(ID3D12Device* device, const char* shader)
{
    ComPtr<ID3DBlob> bytecode, signature;
    check(D3DCompile(shader, std::strlen(shader), "stencil_plane_writeback", nullptr, nullptr, "main", "cs_5_1",
                     0, 0, &bytecode, nullptr), "Compile stencil writer");
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1, &range};
    const D3D12_ROOT_SIGNATURE_DESC root{1, &param};
    check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1_0, &signature, nullptr), "Serialize stencil writer root");
    Writer writer;
    check(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&writer.root)),
          "Create stencil writer root");
    D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
    compute.pRootSignature = writer.root.Get();
    compute.CS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
    check(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&writer.pipeline)), "Create stencil writer PSO");
    return writer;
}

void check_writeback(ID3D12Device* device)
{
    const D3D12_RESOURCE_DESC twin_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
        DXGI_FORMAT_R8_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    auto depth_desc = twin_desc;
    depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    auto typeless_depth = depth_desc;
    typeless_depth.Format = DXGI_FORMAT_R24G8_TYPELESS;
    if (!writeback::supports(twin_desc, typeless_depth))
        throw std::runtime_error("Typeless D24S8 is outside stencil writeback support");
    auto rejected = depth_desc;
    rejected.MipLevels = 2;
    if (writeback::supports(twin_desc, rejected))
        throw std::runtime_error("Accepted different mip counts for stencil and twin");
    rejected = depth_desc;
    rejected.DepthOrArraySize = 2;
    if (writeback::supports(twin_desc, rejected))
        throw std::runtime_error("Accepted different array sizes for stencil and twin");
    rejected = depth_desc;
    rejected.Width++;
    if (writeback::supports(twin_desc, rejected))
        throw std::runtime_error("Unexpected unequal stencil writeback extents");

    writeback::Footprint footprint;
    if (!writeback::query_footprint(device, twin_desc, depth_desc, footprint))
        throw std::runtime_error("No compatible R8 stencil plane footprint");
    auto twin = resource(device, twin_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto depth = resource(device, depth_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    auto through = make_buffer(device, footprint.bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    auto too_short = make_buffer(device, footprint.bytes - 1, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    writeback::CopyPlan plan;
    if (writeback::prepare(twin.Get(), too_short.Get(), depth.Get(), footprint, plan))
        throw std::runtime_error("An undersized stencil buffer was accepted");
    if (!writeback::prepare(twin.Get(), through.Get(), depth.Get(), footprint, plan))
        throw std::runtime_error("Valid stencil writeback was rejected");

    const D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    const D3D12_DESCRIPTOR_HEAP_DESC uav_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> dsv_heap, uav_heap;
    check(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsv_heap)), "Create DSV heap");
    check(device->CreateDescriptorHeap(&uav_desc, IID_PPV_ARGS(&uav_heap)), "Create stencil UAV heap");
    const auto dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_DEPTH_STENCIL_VIEW_DESC dsv_view{DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_DSV_DIMENSION_TEXTURE2D};
    device->CreateDepthStencilView(depth.Get(), &dsv_view, dsv);
    const D3D12_UNORDERED_ACCESS_VIEW_DESC uav_view{DXGI_FORMAT_R8_UINT, D3D12_UAV_DIMENSION_TEXTURE2D};
    device->CreateUnorderedAccessView(twin.Get(), nullptr, &uav_view, uav_heap->GetCPUDescriptorHandleForHeapStart());

    constexpr char shader[] = R"(
RWTexture2D<uint> stencil : register(u0);
[numthreads(8, 4, 1)]
void main(uint3 at : SV_DispatchThreadID)
{
    uint w, h;
    stencil.GetDimensions(w, h);
    if (at.x < w && at.y < h)
        stencil[at.xy] = (3 + 17 * at.x + 31 * at.y) & 255;
}
)";
    const auto writer = create_writer(device, shader);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT planes[2]{};
    UINT64 row_bytes[2]{}, readback_bytes = 0;
    device->GetCopyableFootprints(&depth_desc, 0, 2, 0, planes, nullptr, row_bytes, &readback_bytes);
    if (row_bytes[0] != width * sizeof(UINT) || row_bytes[1] != width)
        throw std::runtime_error("Unexpected depth or stencil plane row size");
    auto before = make_buffer(device, readback_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto after = make_buffer(device, readback_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    ComputeCommands commands(device, nullptr, D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto* list = commands.list.Get();
    auto read_planes = [&](ID3D12Resource* readback) {
        for (UINT i = 0; i < 2; ++i) {
            D3D12_TEXTURE_COPY_LOCATION from{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            from.SubresourceIndex = i;
            D3D12_TEXTURE_COPY_LOCATION to{readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.PlacedFootprint = planes[i];
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    };
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, untouched_stencil, 0, nullptr);
    const D3D12_RECT left{0, 0, width / 2, height};
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0, 1, &left);
    transition(list, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    read_planes(before.Get());
    transition(list, depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    auto* heap = uav_heap.Get();
    list->SetDescriptorHeaps(1, &heap);
    list->SetPipelineState(writer.pipeline.Get());
    list->SetComputeRootSignature(writer.root.Get());
    list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch((width + 7) / 8, (height + 3) / 4, 1);
    transition(list, twin.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    plan.record_to_buffer(list);
    transition(list, through.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition_stencil(list, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_DEST);
    plan.record_to_stencil(list);
    transition_stencil(list, depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    transition(list, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    read_planes(after.Get());
    commands.submit_and_wait(device);

    void *initial = nullptr, *updated = nullptr;
    check(before->Map(0, nullptr, &initial), "Map original depth and stencil");
    check(after->Map(0, nullptr, &updated), "Map updated depth and stencil");
    const auto* original = static_cast<const UINT8*>(initial);
    const auto* written = static_cast<const UINT8*>(updated);
    bool stencil_matches = true, depth_matches = true, seeded_depth = false;
    for (UINT y = 0; y < height; ++y) {
        const auto depth_row = planes[0].Offset + y * planes[0].Footprint.RowPitch;
        const auto stencil_row = planes[1].Offset + y * planes[1].Footprint.RowPitch;
        UINT row_left = 0;
        for (UINT x = 0; x < width; ++x) {
            const auto expected = static_cast<UINT8>(3 + 17 * x + 31 * y);
            stencil_matches &= original[stencil_row + x] == untouched_stencil && written[stencil_row + x] == expected;
            UINT old_depth = 0, new_depth = 0;
            std::memcpy(&old_depth, original + depth_row + x * sizeof(UINT), sizeof(UINT));
            std::memcpy(&new_depth, written + depth_row + x * sizeof(UINT), sizeof(UINT));
            old_depth &= 0x00ffffffu;
            new_depth &= 0x00ffffffu;
            if (!x) row_left = old_depth;
            seeded_depth |= old_depth != row_left;
            depth_matches &= old_depth == new_depth;
        }
    }
    const D3D12_RANGE none{};
    before->Unmap(0, &none);
    after->Unmap(0, &none);
    if (!stencil_matches || !depth_matches || !seeded_depth)
        throw std::runtime_error("Stencil writeback missed its pattern or changed the depth plane");
}

void check_seed_and_partial_writeback(ID3D12Device* device)
{
    constexpr UINT array_size = 2, mips = 3, count = array_size * mips;
    const D3D12_RESOURCE_DESC twin_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 17, 9, array_size, mips,
        DXGI_FORMAT_R8_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    auto depth_desc = twin_desc;
    depth_desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
    depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    writeback::Footprints footprints;
    if (!writeback::query_footprints(device, twin_desc, depth_desc, footprints) ||
        footprints.subresources.size() != count || footprints.scratch_bytes != footprints.subresources[0].bytes)
        throw std::runtime_error("Stencil footprint set does not fit one largest-subresource scratch buffer");
    writeback::Footprint invalid;
    if (writeback::query_footprint(device, twin_desc, depth_desc, invalid) ||
        writeback::query_footprint(device, twin_desc, depth_desc, count, invalid))
        throw std::runtime_error("Accepted a subresource outside the single-plane twin");

    auto twin = resource(device, twin_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    auto depth = resource(device, depth_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    auto through = make_buffer(device, footprints.scratch_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    const D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, count};
    const D3D12_DESCRIPTOR_HEAP_DESC uav_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> dsv_heap, uav_heap;
    check(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsv_heap)), "Create array DSV heap");
    check(device->CreateDescriptorHeap(&uav_desc, IID_PPV_ARGS(&uav_heap)), "Create array stencil UAV heap");
    const auto dsv_start = dsv_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const auto uav_start = uav_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const auto gpu_start = uav_heap->GetGPUDescriptorHandleForHeapStart().ptr;
    const auto dsv_stride = device->GetDescriptorHandleIncrementSize(dsv_desc.Type);
    const auto uav_stride = device->GetDescriptorHandleIncrementSize(uav_desc.Type);

    constexpr char shader[] = R"(
RWTexture2DArray<uint> stencil : register(u0);
[numthreads(8, 4, 1)]
void main(uint3 at : SV_DispatchThreadID)
{
    uint w, h, layers;
    stencil.GetDimensions(w, h, layers);
    if (at.x < w && at.y < h && ((at.x + at.y) & 1) == 0)
        stencil[at.xyz] = (3 + 17 * at.x + 31 * at.y) & 255;
}
)";
    const auto writer = create_writer(device, shader);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT depth_layout[count]{}, stencil_layout[count]{};
    UINT64 depth_bytes = 0, stencil_bytes = 0;
    device->GetCopyableFootprints(&depth_desc, 0, count, 0, depth_layout, nullptr, nullptr, &depth_bytes);
    device->GetCopyableFootprints(&depth_desc, count, count, 0, stencil_layout, nullptr, nullptr, &stencil_bytes);
    auto before = make_buffer(device, depth_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto after = make_buffer(device, depth_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto stencil = make_buffer(device, stencil_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    ComputeCommands commands(device, nullptr, D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto* list = commands.list.Get();
    auto* heap = uav_heap.Get();
    list->SetDescriptorHeaps(1, &heap);
    list->SetPipelineState(writer.pipeline.Get());
    list->SetComputeRootSignature(writer.root.Get());
    const auto move = [&](ID3D12Resource* object, UINT subresource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {object, subresource, from, to};
        list->ResourceBarrier(1, &barrier);
    };
    const auto read = [&](ID3D12Resource* dest, UINT subresource, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout) {
        D3D12_TEXTURE_COPY_LOCATION from{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = subresource;
        D3D12_TEXTURE_COPY_LOCATION to{dest, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = layout;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    };
    const auto left_value = [](UINT sub) { return static_cast<UINT8>(0x20 + 9 * sub); };
    const auto right_value = [](UINT sub) { return static_cast<UINT8>(0x60 + 11 * sub); };
    for (UINT sub = 0; sub < count; ++sub) {
        const auto& footprint = footprints.subresources[sub];
        const auto& size = footprint.placed.Footprint;
        const UINT mip = sub % mips, slice = sub / mips, stencil_index = count + sub;
        writeback::CopyPlan plan;
        if (!writeback::prepare(twin.Get(), through.Get(), depth.Get(), footprint, plan) ||
            plan.source.SubresourceIndex != sub || plan.target.SubresourceIndex != stencil_index)
            throw std::runtime_error("Array stencil copy resolved the wrong subresource");
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv{dsv_start + sub * dsv_stride};
        D3D12_DEPTH_STENCIL_VIEW_DESC depth_view{DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY};
        depth_view.Texture2DArray = {mip, slice, 1};
        device->CreateDepthStencilView(depth.Get(), &depth_view, dsv);
        D3D12_UNORDERED_ACCESS_VIEW_DESC twin_view{DXGI_FORMAT_R8_UINT, D3D12_UAV_DIMENSION_TEXTURE2DARRAY};
        twin_view.Texture2DArray = {mip, slice, 1, 0};
        device->CreateUnorderedAccessView(twin.Get(), nullptr, &twin_view, {uav_start + sub * uav_stride});
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, left_value(sub), 0, nullptr);
        const D3D12_RECT right{static_cast<LONG>(size.Width / 2), 0, static_cast<LONG>(size.Width), static_cast<LONG>(size.Height)};
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.75f, right_value(sub), 1, &right);

        move(depth.Get(), sub, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        read(before.Get(), sub, depth_layout[sub]);
        move(depth.Get(), stencil_index, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        move(twin.Get(), sub, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        plan.record_from_stencil(list);
        transition(list, through.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        plan.record_to_twin(list);

        move(twin.Get(), sub, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetComputeRootDescriptorTable(0, {gpu_start + sub * uav_stride});
        list->Dispatch((size.Width + 7) / 8, (size.Height + 3) / 4, 1);
        move(twin.Get(), sub, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(list, through.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        plan.record_to_buffer(list);
        transition(list, through.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        move(depth.Get(), stencil_index, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        plan.record_to_stencil(list);
        move(depth.Get(), stencil_index, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(list, through.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        read(stencil.Get(), stencil_index, stencil_layout[sub]);
        read(after.Get(), sub, depth_layout[sub]);
    }
    commands.submit_and_wait(device);

    void *old_depth = nullptr, *new_depth = nullptr, *new_stencil = nullptr;
    check(before->Map(0, nullptr, &old_depth), "Map original array depth");
    check(after->Map(0, nullptr, &new_depth), "Map final array depth");
    check(stencil->Map(0, nullptr, &new_stencil), "Map final array stencil only");
    bool matches = true;
    for (UINT sub = 0; sub < count; ++sub) {
        const auto& d = depth_layout[sub];
        const auto& s = stencil_layout[sub];
        for (UINT y = 0; y < s.Footprint.Height; ++y)
            for (UINT x = 0; x < s.Footprint.Width; ++x) {
                const bool updated = ((x + y) & 1) == 0;
                const UINT8 expected = updated ? static_cast<UINT8>(3 + 17 * x + 31 * y)
                    : x < s.Footprint.Width / 2 ? left_value(sub) : right_value(sub);
                const auto stencil_offset = s.Offset + UINT64{y} * s.Footprint.RowPitch + x;
                const auto depth_offset = d.Offset + UINT64{y} * d.Footprint.RowPitch + x * sizeof(UINT);
                UINT original, final;
                std::memcpy(&original, static_cast<const UINT8*>(old_depth) + depth_offset, sizeof(original));
                std::memcpy(&final, static_cast<const UINT8*>(new_depth) + depth_offset, sizeof(final));
                if (static_cast<const UINT8*>(new_stencil)[stencil_offset] != expected ||
                    ((original ^ final) & 0x00ffffffu) != 0) {
                    if (matches) std::fprintf(stderr, "First mismatch at subresource %u, texel (%u, %u)\n", sub, x, y);
                    matches = false;
                }
            }
    }
    const D3D12_RANGE none{};
    before->Unmap(0, &none);
    after->Unmap(0, &none);
    stencil->Unmap(0, &none);
    if (!matches)
        throw std::runtime_error("Partial array stencil writes changed the depth plane or lost stencil history");
}

} // namespace

int main(int argc, char** argv) try
{
    ComPtr<ID3D12Debug> debug;
    const bool debug_layer = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
    if (debug_layer) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
    ComPtr<ID3D12Device> device;
    if (argc == 2 && std::strcmp(argv[1], "hardware") == 0) {
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 77;
    } else if (argc == 1) {
        ComPtr<IDXGIAdapter> warp;
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 77;
    } else {
        return 2;
    }
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 description{};
    check(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)), "Identify stencil adapter");
    check(adapter->GetDesc1(&description), "Read stencil adapter description");
    std::printf("adapter=%ls debug_layer=%s\n", description.Description, debug_layer ? "enabled" : "unavailable");
    ComPtr<ID3D12InfoQueue> messages;
    if (debug_layer) {
        check(device.As(&messages), "Read stencil debug info queue");
        D3D12_MESSAGE_SEVERITY severities[]{D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR};
        D3D12_INFO_QUEUE_FILTER filter{};
        filter.AllowList.NumSeverities = _countof(severities);
        filter.AllowList.pSeverityList = severities;
        check(messages->PushStorageFilter(&filter), "Set stencil debug error filter");
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT store{DXGI_FORMAT_R8_UINT};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &store, sizeof(store))) ||
        !(store.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
        std::puts("R8_UINT typed UAV store unavailable");
        return 77;
    }
    check_writeback(device.Get());
    check_seed_and_partial_writeback(device.Get());
    if (messages && messages->GetNumStoredMessagesAllowedByRetrievalFilter()) {
        SIZE_T size = 0;
        check(messages->GetMessage(0, nullptr, &size), "Measure first stencil debug error");
        std::vector<unsigned char> storage(size);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        check(messages->GetMessage(0, message, &size), "Read first stencil debug error");
        throw std::runtime_error(message->pDescription);
    }
    std::puts("R8_UINT UAV stencil writes preserve the depth plane and untouched stencil texels in every mip and array slice.");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
