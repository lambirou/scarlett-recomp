#pragma once

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace x2w_startup::depth_plane_writeback {

struct Pipeline {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> state;
};

inline constexpr D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc()
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R16_UINT;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Texture2D.MipLevels = 1;
    return desc;
}

inline constexpr D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc()
{
    D3D12_DEPTH_STENCIL_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipSlice = 0;
    return desc;
}

inline bool supports(const D3D12_RESOURCE_DESC& twin, const D3D12_RESOURCE_DESC& depth)
{
    const auto single_surface = [](const D3D12_RESOURCE_DESC& desc) {
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            desc.DepthOrArraySize == 1 && desc.MipLevels == 1 &&
            desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0;
    };
    return single_surface(twin) && single_surface(depth) &&
        twin.Format == DXGI_FORMAT_R16_TYPELESS &&
        !(twin.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
        (depth.Format == DXGI_FORMAT_R24G8_TYPELESS || depth.Format == DXGI_FORMAT_D24_UNORM_S8_UINT) &&
        (depth.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        depth.Width && depth.Height && twin.Width == depth.Width && twin.Height == depth.Height &&
        depth.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && depth.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}

inline HRESULT create_pipeline(ID3D12Device* device, Pipeline& pipeline)
{
    if (!device) return E_INVALIDARG;

    static constexpr char shader[] = R"(
Texture2D<uint> depthSteps : register(t0);

float4 vertex(uint id : SV_VertexID) : SV_Position
{
    float2 corner = float2((id << 1) & 2, id & 2);
    return float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);
}

float pixel(float4 position : SV_Position) : SV_Depth
{
    return float(depthSteps.Load(int3(int2(position.xy), 0))) * asfloat(0x37800080);
}
)";
    Microsoft::WRL::ComPtr<ID3DBlob> vs, ps, signature;
    HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, "depth_plane_writeback", nullptr, nullptr,
                            "vertex", "vs_5_1", 0, 0, vs.GetAddressOf(), nullptr);
    if (FAILED(hr)) return hr;
    hr = D3DCompile(shader, sizeof(shader) - 1, "depth_plane_writeback", nullptr, nullptr,
                    "pixel", "ps_5_1", 0, 0, ps.GetAddressOf(), nullptr);
    if (FAILED(hr)) return hr;

    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable = {1, &range};
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC root{1, &parameter, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    hr = D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1_0, signature.GetAddressOf(), nullptr);
    if (FAILED(hr)) return hr;

    Pipeline result;
    hr = device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                     IID_PPV_ARGS(result.root.GetAddressOf()));
    if (FAILED(hr)) return hr;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = result.root.Get();
    desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    desc.SampleMask = ~0u;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthEnable = TRUE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.StencilEnable = FALSE;
    desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                       D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.SampleDesc.Count = 1;
    hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(result.state.GetAddressOf()));
    if (SUCCEEDED(hr)) pipeline = result;
    return hr;
}

// The caller writes srv_desc() into srv_heap and dsv_desc() into dsv, and
// retains both descriptors, their heaps, the resources and the pipeline until
// execution completes. The twin must be in PIXEL_SHADER_RESOURCE and depth
// in DEPTH_WRITE. The draw replaces the list's graphics bindings and viewport.
inline bool record(ID3D12GraphicsCommandList* list, const Pipeline& pipeline,
                   ID3D12Resource* twin, ID3D12Resource* depth, ID3D12DescriptorHeap* srv_heap,
                   D3D12_GPU_DESCRIPTOR_HANDLE srv, D3D12_CPU_DESCRIPTOR_HANDLE dsv)
{
    if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !pipeline.root || !pipeline.state ||
        !twin || !depth || !srv_heap || !srv.ptr || !dsv.ptr)
        return false;
    const auto heap_desc = srv_heap->GetDesc();
    if (heap_desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
        !(heap_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
        return false;
    const auto target = depth->GetDesc();
    if (!supports(twin->GetDesc(), target)) return false;

    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target.Width), static_cast<float>(target.Height), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(target.Width), static_cast<LONG>(target.Height)};
    list->SetPipelineState(pipeline.state.Get());
    list->SetGraphicsRootSignature(pipeline.root.Get());
    list->SetDescriptorHeaps(1, &srv_heap);
    list->SetGraphicsRootDescriptorTable(0, srv);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    return true;
}

}  // namespace x2w_startup::depth_plane_writeback
