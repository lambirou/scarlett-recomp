#include "startup_stubs/host_pso_library.h"

#include <array>
#include <cstdio>
#include <cstring>

namespace {

struct alignas(void*) Shader {
    UINT tag;
    D3D12_SHADER_BYTECODE code;
};

struct alignas(void*) Targets {
    UINT tag;
    D3D12_RT_FORMAT_ARRAY formats;
};

struct alignas(void*) Depth {
    UINT tag;
    D3D12_DEPTH_STENCIL_DESC1 state;
};

struct Stream {
    Shader shader;
    Targets targets;
    Depth depth;
};

std::size_t subobject_size(UINT tag)
{
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) return sizeof(Shader);
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) return sizeof(Targets);
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
        tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) return sizeof(Depth);
    return 0;
}

auto fingerprint(Stream& stream)
{
    return x2w_startup::host_pso::stream_key({sizeof(stream), &stream}, subobject_size);
}

bool names_follow_payload()
{
    using x2w_startup::host_pso::LibraryFile;
    const LibraryFile::Names names{std::wstring(64, L'a'), std::wstring(64, L'b')};
    LibraryFile::Names loaded;
    std::vector<char> bytes;
    constexpr char payload[] = "opaque driver data";
    const auto offset = LibraryFile::write_names(bytes, names, sizeof(payload));
    if (!offset) return false;
    std::memcpy(bytes.data() + offset, payload, sizeof(payload));
    LibraryFile::seal(bytes);
    if (LibraryFile::read(bytes, loaded) != offset || loaded != names || loaded.count(std::wstring(64, L'c'))) return false;
    if (std::memcmp(bytes.data() + offset, payload, sizeof(payload))) return false;

    auto damaged = bytes;
    damaged.back() ^= 1;
    if (LibraryFile::read(damaged, loaded)) return false;
    damaged = bytes;
    damaged[LibraryFile::names_offset] = 'c';
    if (LibraryFile::read(damaged, loaded)) return false;
    damaged = bytes;
    damaged[6] = '2';
    if (LibraryFile::read(damaged, loaded)) return false;
    damaged = bytes;
    std::memcpy(damaged.data() + LibraryFile::names_offset + LibraryFile::name_bytes,
                damaged.data() + LibraryFile::names_offset, LibraryFile::name_bytes);
    LibraryFile::seal(damaged);
    return !LibraryFile::read(damaged, loaded);
}

} // namespace

int main()
{
    std::array<unsigned char, 8> first{0, 1, 2, 3, 4, 5, 6, 7};
    auto second = first;
    Stream original{};
    original.shader.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
    original.shader.code = {first.data(), first.size()};
    original.targets.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    original.targets.formats.NumRenderTargets = 1;
    original.targets.formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    original.depth.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1;
    original.depth.state.DepthEnable = TRUE;
    original.depth.state.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;

    Stream copy{};
    std::memcpy(&copy, &original, sizeof(copy));
    copy.shader.code.pShaderBytecode = second.data();
    const auto key = fingerprint(original);
    if (key.empty() || fingerprint(copy) != key) return 1;
    second[3] ^= 1;
    if (fingerprint(copy) == key) return 2;
    second[3] ^= 1;
    copy.depth.state.DepthBoundsTestEnable = TRUE;
    if (fingerprint(copy) == key) return 3;
    copy.depth.state.DepthBoundsTestEnable = FALSE;
    copy.targets.formats.RTFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (fingerprint(copy) == key) return 4;
    copy.targets.formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fingerprint(copy) != key) return 5;
    copy.depth.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING;
    if (!fingerprint(copy).empty()) return 6;
    if (!names_follow_payload()) return 7;
    std::puts("host PSO streams key by stage contents, depth state and attachment format; unknown pointer subobjects bypass");
    std::puts("host PSO library verifies its complete key list and payload before exposing any names");
    return 0;
}
