#include "desktop_gpu.h"
#include "startup_stubs/depth_plane_writeback.h"

#include <dxgi1_4.h>

#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
namespace writeback = x2w_startup::depth_plane_writeback;

namespace {

constexpr UINT width = 3, height = 2;
constexpr std::uint16_t steps[height][width]{{0, 1, 0x1234}, {0xffff, 0x8000, 0xfffe}};

void check_writeback(ID3D12Device* device)
{
    const D3D12_RESOURCE_DESC twin_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
        DXGI_FORMAT_R16_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    auto depth_desc = twin_desc;
    depth_desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
    depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    auto rejected = depth_desc;
    rejected.MipLevels = 2;
    if (writeback::supports(twin_desc, rejected))
        throw std::runtime_error("Unexpected mipmapped writeback support");

    auto twin = resource(device, twin_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    auto actual = resource(device, depth_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    auto expected = resource(device, depth_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    auto untouched = resource(device, depth_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT source_footprint{};
    UINT64 source_bytes = 0;
    device->GetCopyableFootprints(&twin_desc, 0, 1, 0, &source_footprint, nullptr, nullptr, &source_bytes);
    auto upload = make_buffer(device, source_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    const D3D12_RANGE none{};
    void* mapped = nullptr;
    check(upload->Map(0, &none, &mapped), "Map depth steps");
    for (UINT y = 0; y < height; ++y) {
        const auto offset = source_footprint.Offset + y * source_footprint.Footprint.RowPitch;
        std::memcpy(static_cast<unsigned char*>(mapped) + offset, steps[y], sizeof(steps[y]));
    }
    upload->Unmap(0, nullptr);

    const D3D12_DESCRIPTOR_HEAP_DESC srv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 3,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> srv_heap, dsv_heap;
    check(device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&srv_heap)), "Create depth-step SRV heap");
    check(device->CreateDescriptorHeap(&dsv_heap_desc, IID_PPV_ARGS(&dsv_heap)), "Create depth-output DSV heap");
    const auto srv = writeback::srv_desc();
    const auto dsv = writeback::dsv_desc();
    device->CreateShaderResourceView(twin.Get(), &srv, srv_heap->GetCPUDescriptorHandleForHeapStart());
    const auto first_dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
    const UINT dsv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const D3D12_CPU_DESCRIPTOR_HANDLE output_views[]{
        first_dsv, {first_dsv.ptr + dsv_stride}, {first_dsv.ptr + 2 * dsv_stride}};
    ID3D12Resource* outputs[]{actual.Get(), expected.Get(), untouched.Get()};
    for (UINT i = 0; i < 3; ++i)
        device->CreateDepthStencilView(outputs[i], &dsv, output_views[i]);

    writeback::Pipeline pipeline;
    check(writeback::create_pipeline(device, pipeline), "Create depth plane writeback pipeline");
    ComputeCommands commands(device, nullptr, D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto* list = commands.list.Get();
    D3D12_TEXTURE_COPY_LOCATION source{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    source.PlacedFootprint = source_footprint;
    const D3D12_TEXTURE_COPY_LOCATION target{twin.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
    transition(list, twin.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    for (auto view : output_views)
        list->ClearDepthStencilView(view, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 0xa7, 0, nullptr);
    for (LONG y = 0; y < height; ++y) {
        for (LONG x = 0; x < width; ++x) {
            const D3D12_RECT cell{x, y, x + 1, y + 1};
            const float value = static_cast<float>(steps[y][x]) / 65535.0f;
            list->ClearDepthStencilView(output_views[1], D3D12_CLEAR_FLAG_DEPTH, value, 0, 1, &cell);
        }
    }
    if (!writeback::record(list, pipeline, twin.Get(), actual.Get(), srv_heap.Get(),
                           srv_heap->GetGPUDescriptorHandleForHeapStart(), first_dsv))
        throw std::runtime_error("Depth plane writeback was rejected");

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT planes[2]{};
    UINT64 row_bytes[2]{}, buffer_bytes = 0;
    device->GetCopyableFootprints(&depth_desc, 0, 2, 0, planes, nullptr, row_bytes, &buffer_bytes);
    ComPtr<ID3D12Resource> readbacks[3];
    for (UINT i = 0; i < 3; ++i) {
        readbacks[i] = make_buffer(device, buffer_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(list, outputs[i], D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT plane = 0; plane < 2; ++plane) {
            D3D12_TEXTURE_COPY_LOCATION from{outputs[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            from.SubresourceIndex = plane;
            D3D12_TEXTURE_COPY_LOCATION to{readbacks[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.PlacedFootprint = planes[plane];
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    }
    commands.submit_and_wait(device);

    void* bytes[3]{};
    for (UINT i = 0; i < 3; ++i)
        check(readbacks[i]->Map(0, nullptr, &bytes[i]), "Map depth and stencil readback");
    bool depth_matches = true, stencil_matches = true, changed_depth = false;
    for (UINT y = 0; y < height; ++y) {
        const auto depth_at = planes[0].Offset + y * planes[0].Footprint.RowPitch;
        const auto stencil_at = planes[1].Offset + y * planes[1].Footprint.RowPitch;
        auto* out = static_cast<const unsigned char*>(bytes[0]);
        auto* reference = static_cast<const unsigned char*>(bytes[1]);
        auto* control = static_cast<const unsigned char*>(bytes[2]);
        depth_matches &= std::memcmp(out + depth_at, reference + depth_at, static_cast<size_t>(row_bytes[0])) == 0;
        stencil_matches &= std::memcmp(out + stencil_at, control + stencil_at, static_cast<size_t>(row_bytes[1])) == 0;
        changed_depth |= std::memcmp(out + depth_at, control + depth_at, static_cast<size_t>(row_bytes[0])) != 0;
    }
    for (const auto& readback : readbacks)
        readback->Unmap(0, &none);
    if (!depth_matches || !stencil_matches || !changed_depth)
        throw std::runtime_error("Depth writeback differs from per-texel clears or changed stencil");
}

}  // namespace

int main() try
{
    ComPtr<IDXGIFactory4> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return 77;
    check_writeback(device.Get());
    std::puts("R16 steps match per-texel D24 depth clears and preserve the stencil plane.");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
