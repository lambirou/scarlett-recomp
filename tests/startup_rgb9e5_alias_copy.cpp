#include "desktop_gpu.h"
#include "startup_stubs/rgb9e5_alias_copy.h"

#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace alias_copy = x2w_startup::rgb9e5_alias_copy;

namespace {

constexpr UINT width = 259, height = 3;
constexpr UINT pattern[]{0x84020100, 0, 0xFFFFFFFF, 0x08110203, 0x8B012421, 0xA5601380, 0x02200407, 0x07FC01FF};
constexpr std::array<UINT, 3> pattern_offsets{0, 3, 5};
constexpr UINT pair_count = static_cast<UINT>(pattern_offsets.size());

ComPtr<ID3D12PipelineState> compute(ID3D12Device* device, ID3D12RootSignature* root, const char* entry)
{
    constexpr char shader[] = R"(
RWTexture2D<uint> packed : register(u0);
RWStructuredBuffer<float4> observed : register(u1);
Texture2D<float4> sharedExp : register(t0);
SamplerState pointClamp : register(s0);
cbuffer Pattern : register(b0) { uint patternOffset; }

[numthreads(8, 4, 1)]
void writeWords(uint3 id : SV_DispatchThreadID)
{
    static const uint words[] = {0x84020100, 0, 0xFFFFFFFF, 0x08110203, 0x8B012421, 0xA5601380, 0x02200407, 0x07FC01FF};
    uint width, height;
    packed.GetDimensions(width, height);
    if (id.x < width && id.y < height)
        packed[id.xy] = words[(id.x + id.y + patternOffset) & 7];
}

[numthreads(8, 4, 1)]
void sampleWords(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    sharedExp.GetDimensions(width, height);
    if (id.x < width && id.y < height) {
        float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
        observed[id.y * width + id.x] = sharedExp.SampleLevel(pointClamp, uv, 0.0);
    }
}
)";
    ComPtr<ID3DBlob> bytecode;
    check(D3DCompile(shader, sizeof(shader) - 1, "rgb9e5_alias_copy", nullptr, nullptr, entry, "cs_5_1", 0, 0,
                     &bytecode, nullptr), entry);
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.CS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pso;
    check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)), "Create RGB9E5 fixture PSO");
    return pso;
}

void check_copy(ID3D12Device* device)
{
    const D3D12_RESOURCE_DESC input{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
        DXGI_FORMAT_R32_UINT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    auto output = input;
    output.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    output.Flags = D3D12_RESOURCE_FLAG_NONE;
    const auto refuse = [&](const D3D12_RESOURCE_DESC& descriptor) {
        if (alias_copy::supports(input, descriptor)) throw std::runtime_error("Unsupported RGB9E5 alias accepted");
    };
    auto wrong = output;
    wrong.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    refuse(wrong);
    wrong = output;
    wrong.Width--;
    refuse(wrong);
    wrong = output;
    wrong.MipLevels = 2;
    refuse(wrong);
    wrong = output;
    wrong.DepthOrArraySize = 2;
    refuse(wrong);
    wrong = output;
    wrong.SampleDesc.Count = 2;
    refuse(wrong);
    wrong = input;
    wrong.Format = DXGI_FORMAT_R32_FLOAT;
    if (alias_copy::supports(wrong, output)) throw std::runtime_error("A float source was accepted");

    struct Pair {
        ComPtr<ID3D12Resource> source, target;
        alias_copy::Footprint footprint;
        alias_copy::CopyPlan plan;
    };
    std::array<Pair, pair_count> pairs;
    for (UINT i = 0; i < pair_count; ++i) {
        auto source_desc = input;
        auto target_desc = output;
        if (i == pair_count - 1) source_desc.Height = target_desc.Height = height + 1;
        auto& pair = pairs[i];
        if (!alias_copy::query_footprint(device, source_desc, target_desc, pair.footprint))
            throw std::runtime_error("No compatible RGB9E5 alias footprint");
        pair.source = resource(device, source_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        pair.target = resource(device, target_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    }

    alias_copy::RecordingRows rows;
    std::vector<ComPtr<ID3D12Resource>> held_rows;
    const auto allocate_rows = [&](UINT64 bytes) {
        held_rows.push_back(make_buffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON));
        return held_rows.back().Get();
    };
    const auto reject_allocation = [](UINT64) -> ID3D12Resource* { return nullptr; };
    const auto& first = pairs.front();
    auto too_short = make_buffer(device, first.footprint.bytes - 1, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    alias_copy::CopyPlan rejected;
    if (alias_copy::prepare(first.source.Get(), too_short.Get(), first.target.Get(), first.footprint, rejected))
        throw std::runtime_error("An undersized RGB9E5 alias buffer was accepted");

    constexpr UINT stride = 4 * sizeof(float);
    constexpr UINT max_texels = width * (height + 1);
    constexpr UINT64 decoded_bytes = max_texels * stride;
    const D3D12_RESOURCE_DESC decoded_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, decoded_bytes, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    auto decoded = resource(device, decoded_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    constexpr UINT64 placement = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const UINT64 raw_stride = (pairs.back().footprint.bytes + placement - 1) / placement * placement;
    auto sampled_readback = make_buffer(device, pair_count * decoded_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto raw_readback = make_buffer(device, pair_count * raw_stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3 * pair_count,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> views;
    check(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&views)), "Create RGB9E5 fixture descriptor heap");
    const auto cpu = views->GetCPUDescriptorHandleForHeapStart();
    const UINT step = device->GetDescriptorHandleIncrementSize(heap_desc.Type);
    const D3D12_UNORDERED_ACCESS_VIEW_DESC source_view{input.Format, D3D12_UAV_DIMENSION_TEXTURE2D};
    D3D12_UNORDERED_ACCESS_VIEW_DESC sampled_view{DXGI_FORMAT_UNKNOWN, D3D12_UAV_DIMENSION_BUFFER};
    sampled_view.Buffer.NumElements = max_texels;
    sampled_view.Buffer.StructureByteStride = stride;
    D3D12_SHADER_RESOURCE_VIEW_DESC target_view{output.Format, D3D12_SRV_DIMENSION_TEXTURE2D,
        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    target_view.Texture2D.MipLevels = 1;
    for (UINT i = 0; i < pair_count; ++i) {
        const auto base = cpu.ptr + 3 * i * step;
        device->CreateUnorderedAccessView(pairs[i].source.Get(), nullptr, &source_view, {base});
        device->CreateUnorderedAccessView(decoded.Get(), nullptr, &sampled_view, {base + step});
        device->CreateShaderResourceView(pairs[i].target.Get(), &target_view, {base + 2 * step});
    }

    const D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0},
                                          {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 2}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {2, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 1};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxAnisotropy = 1;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{2, params, 1, &sampler};
    ComPtr<ID3DBlob> signature;
    check(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &signature, nullptr),
          "Serialize RGB9E5 fixture root");
    ComPtr<ID3D12RootSignature> root;
    check(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root)),
          "Create RGB9E5 fixture root");
    auto write = compute(device, root.Get(), "writeWords");
    auto sample = compute(device, root.Get(), "sampleWords");
    ComputeCommands commands(device, nullptr, D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto* list = commands.list.Get();
    auto* heap = views.Get();
    list->SetDescriptorHeaps(1, &heap);
    list->SetComputeRootSignature(root.Get());
    const auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
    ID3D12Resource* previous_rows = nullptr;
    for (UINT pass = 0; pass < pair_count; ++pass) {
        auto& pair = pairs[pass];
        const bool grows = pass == pair_count - 1;
        if (grows && (rows.acquire(pair.footprint.bytes, reject_allocation) ||
            rows.acquire(first.footprint.bytes, reject_allocation) != previous_rows))
            throw std::runtime_error("Failed growth discarded the current RGB9E5 rows");
        auto* through = rows.acquire(pair.footprint.bytes, allocate_rows);
        const bool expect_reuse = pass != 0 && !grows;
        if (!through || (through == previous_rows) != expect_reuse || held_rows.size() != (grows ? 2 : 1) ||
            rows.acquire(first.footprint.bytes, reject_allocation) != through)
            throw std::runtime_error("Unexpected RGB9E5 recording row allocation or reuse");
        auto wrong_pitch = pair.footprint;
        wrong_pitch.to.Footprint.RowPitch += D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
        if (alias_copy::prepare(pair.source.Get(), through, pair.target.Get(), wrong_pitch, rejected))
            throw std::runtime_error("Different RGB9E5 row pitches were accepted");
        if (!alias_copy::prepare(pair.source.Get(), through, pair.target.Get(), pair.footprint, pair.plan))
            throw std::runtime_error("Valid RGB9E5 alias copy was refused");
        transition(list, through, through == previous_rows ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        list->SetComputeRootDescriptorTable(0, {gpu.ptr + 3 * pass * step});
        list->SetPipelineState(write.Get());
        list->SetComputeRoot32BitConstant(1, pattern_offsets[pass], 0);
        list->Dispatch((width + 7) / 8, (pair.footprint.from.Footprint.Height + 3) / 4, 1);
        transition(list, pair.source.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        pair.plan.record_to_buffer(list);
        transition(list, through, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        pair.plan.record_to_texture(list);
        previous_rows = through;
    }

    for (UINT pass = 0; pass < pair_count; ++pass) {
        const auto& pair = pairs[pass];
        const UINT surface_height = pair.footprint.to.Footprint.Height;
        transition(list, pair.target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (pass) transition(list, decoded.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetComputeRootDescriptorTable(0, {gpu.ptr + 3 * pass * step});
        list->SetPipelineState(sample.Get());
        list->Dispatch((width + 7) / 8, (surface_height + 3) / 4, 1);
        transition(list, decoded.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(sampled_readback.Get(), pass * decoded_bytes, decoded.Get(), 0, width * surface_height * stride);
        transition(list, pair.target.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION raw{raw_readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        raw.PlacedFootprint = pair.footprint.to;
        raw.PlacedFootprint.Offset += pass * raw_stride;
        list->CopyTextureRegion(&raw, 0, 0, 0, &pair.plan.target, nullptr);
    }
    commands.submit_and_wait(device);

    void *words = nullptr, *colors = nullptr;
    check(raw_readback->Map(0, nullptr, &words), "Map RGB9E5 alias words");
    check(sampled_readback->Map(0, nullptr, &colors), "Map decoded RGB9E5 colors");
    bool matches = true;
    for (UINT pass = 0; pass < pair_count; ++pass) {
        const auto& footprint = pairs[pass].footprint.to.Footprint;
        for (UINT y = 0; y < footprint.Height; ++y) {
            const auto* row = static_cast<const unsigned char*>(words) + pass * raw_stride + y * footprint.RowPitch;
            for (UINT x = 0; x < width; ++x) {
                const UINT expected = pattern[(x + y + pattern_offsets[pass]) & 7];
                UINT actual = 0;
                std::memcpy(&actual, row + x * sizeof(actual), sizeof(actual));
                const auto* color = reinterpret_cast<const float*>(static_cast<const unsigned char*>(colors) +
                    pass * decoded_bytes + (y * width + x) * stride);
                const int exponent = static_cast<int>(expected >> 27) - 24;
                bool texel_matches = actual == expected;
                for (unsigned channel = 0; channel < 3; ++channel) {
                    const auto mantissa = (expected >> (9 * channel)) & 511;
                    texel_matches &= color[channel] == std::ldexp(static_cast<float>(mantissa), exponent);
                }
                if (!texel_matches && matches)
                    std::fprintf(stderr, "RGB9E5 pass %u (%u,%u) expected word %08x, got %08x and color (%g,%g,%g,%g)\n",
                                pass, x, y, expected, actual, color[0], color[1], color[2], color[3]);
                matches &= texel_matches;
            }
        }
    }
    const D3D12_RANGE no_writes{};
    raw_readback->Unmap(0, &no_writes);
    sampled_readback->Unmap(0, &no_writes);
    if (!matches) throw std::runtime_error("RGB9E5 raw or sampled readback differs");
}

void check_subresources(ID3D12Device* device, D3D12_RESOURCE_DIMENSION dimension,
                        UINT height, UINT16 layers, UINT expected_subresources)
{
    const D3D12_RESOURCE_DESC source_desc{dimension, 0, 67, height, layers, 3,
        DXGI_FORMAT_R32_UINT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    auto target_desc = source_desc;
    target_desc.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    const UINT count = alias_copy::subresource_count(source_desc);
    if (count != expected_subresources) throw std::runtime_error("Wrong RGB9E5 subresource count");
    alias_copy::Footprint invalid;
    if (alias_copy::query_footprint(device, source_desc, target_desc, invalid, count))
        throw std::runtime_error("Out-of-range RGB9E5 subresource accepted");

    std::vector<alias_copy::Footprint> footprints(count);
    std::vector<UINT64> offsets(count);
    UINT64 scratch_bytes = 0, transfer_bytes = 0;
    const UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    for (UINT subresource = 0; subresource < count; ++subresource) {
        auto& copy = footprints[subresource];
        if (!alias_copy::query_footprint(device, source_desc, target_desc, copy, subresource))
            throw std::runtime_error("No RGB9E5 footprint for a valid subresource");
        offsets[subresource] = transfer_bytes;
        transfer_bytes += (copy.bytes + alignment - 1) & ~(alignment - 1);
        scratch_bytes = (std::max)(scratch_bytes, copy.bytes);
    }

    auto source = resource(device, source_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    auto target = resource(device, target_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    auto scratch = make_buffer(device, scratch_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    auto upload = make_buffer(device, transfer_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = make_buffer(device, transfer_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto visit_words = [&](unsigned char* mapped, auto visit) {
        for (UINT subresource = 0; subresource < count; ++subresource) {
            const auto& layout = footprints[subresource].from.Footprint;
            for (UINT z = 0; z < layout.Depth; ++z)
                for (UINT y = 0; y < layout.Height; ++y)
                    for (UINT x = 0; x < layout.Width; ++x) {
                        auto* word = mapped + offsets[subresource] +
                            (UINT64{z} * layout.Height + y) * layout.RowPitch + x * sizeof(UINT);
                        const UINT expected = 0x84000000u | (subresource << 20) | (z << 16) | (y << 8) | x;
                        visit(word, expected);
                    }
        }
    };
    void* mapped = nullptr;
    const D3D12_RANGE empty{};
    check(upload->Map(0, &empty, &mapped), "Map RGB9E5 subresource upload");
    visit_words(static_cast<unsigned char*>(mapped), [](unsigned char* word, UINT expected) {
        std::memcpy(word, &expected, sizeof(expected));
    });
    upload->Unmap(0, nullptr);

    ComputeCommands commands(device, nullptr, D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto* list = commands.list.Get();
    std::vector<alias_copy::CopyPlan> plans(count);
    for (UINT subresource = 0; subresource < count; ++subresource) {
        const auto& footprint = footprints[subresource];
        auto& plan = plans[subresource];
        if (!alias_copy::prepare(source.Get(), scratch.Get(), target.Get(), footprint, plan))
            throw std::runtime_error("No RGB9E5 copy plan for a valid subresource");
        D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = footprint.from;
        from.PlacedFootprint.Offset = offsets[subresource];
        list->CopyTextureRegion(&plan.source, 0, 0, 0, &from, nullptr);
    }
    transition(list, source.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT subresource = 0; subresource < count; ++subresource) {
        const auto& plan = plans[subresource];
        if (subresource) transition(list, scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        plan.record_to_buffer(list);
        transition(list, scratch.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        plan.record_to_texture(list);
    }
    transition(list, target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT subresource = 0; subresource < count; ++subresource) {
        D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = footprints[subresource].to;
        to.PlacedFootprint.Offset = offsets[subresource];
        list->CopyTextureRegion(&to, 0, 0, 0, &plans[subresource].target, nullptr);
    }
    commands.submit_and_wait(device);

    check(readback->Map(0, nullptr, &mapped), "Map RGB9E5 subresource readback");
    bool matches = true;
    visit_words(static_cast<unsigned char*>(mapped), [&](const unsigned char* word, UINT expected) {
        UINT actual = 0;
        std::memcpy(&actual, word, sizeof(actual));
        if (matches && actual != expected)
            std::fprintf(stderr, "RGB9E5 dimension %u expected %08x, got %08x\n",
                         static_cast<UINT>(dimension), expected, actual);
        matches &= actual == expected;
    });
    readback->Unmap(0, &empty);
    if (!matches) throw std::runtime_error("RGB9E5 subresource readback differs");
}

} // namespace

int main(int argc, char** argv) try
{
    ComPtr<ID3D12Device> device;
    if (argc == 2 && std::strcmp(argv[1], "hardware") == 0) {
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 77;
    } else if (argc == 1) {
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
        ComPtr<IDXGIAdapter> warp;
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 77;
    } else {
        return 2;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT input{DXGI_FORMAT_R32_UINT}, output{DXGI_FORMAT_R9G9B9E5_SHAREDEXP};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &input, sizeof(input))) ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &output, sizeof(output))) ||
        !(input.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
        !(output.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) || !(output.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) {
        std::puts("R32_UINT UAV store or RGB9E5 SRV sampling unavailable");
        return 77;
    }
    check_copy(device.Get());
    check_subresources(device.Get(), D3D12_RESOURCE_DIMENSION_TEXTURE2D, 7, 3, 9);
    if ((input.Support1 & output.Support1) & D3D12_FORMAT_SUPPORT1_TEXTURE1D)
        check_subresources(device.Get(), D3D12_RESOURCE_DIMENSION_TEXTURE1D, 1, 1, 3);
    if ((input.Support1 & output.Support1) & D3D12_FORMAT_SUPPORT1_TEXTURE3D)
        check_subresources(device.Get(), D3D12_RESOURCE_DIMENSION_TEXTURE3D, 7, 5, 3);
    std::puts("Three independent R32_UINT patterns survive RGB9E5 row reuse and growth.");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
