#pragma once

#include <cstddef>
#include <d3d12.h>

#ifdef X2W_NATIVE_SHADERS
#include "local_log.h"
#include "shader_dxil_compiler.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <dxgi1_4.h>
#include <wrl/client.h>
#endif

namespace x2w_startup::host_pso {

#ifdef X2W_NATIVE_SHADERS
using Microsoft::WRL::ComPtr;

inline const wchar_t* directory() noexcept
{
    static wchar_t path[MAX_PATH]{};
    static const bool available = [] {
        wchar_t setting[4]{};
        if (GetEnvironmentVariableW(L"X2W_D3D12_PSO_LIBRARY", setting, 4) == 1 && setting[0] == L'0') return false;
        const auto size = GetEnvironmentVariableW(L"X2W_SHADER_CACHE", path, MAX_PATH);
        return size && size < MAX_PATH;
    }();
    return available ? path : nullptr;
}

inline constexpr GUID root_digest_id{0x99ab35db, 0x33fd, 0x46e9, {0x8c, 0xd3, 0xce, 0x14, 0x4a, 0x6f, 0x88, 0x12}};

// Static-sampler PSOs remain on the creation path. A driver can retain a
// sampler table offset whose assignment changes on a later startup.
inline void remember_root(ID3D12RootSignature* root, const void* bytes, SIZE_T size, bool static_samplers) noexcept
{
    if (!root || !directory() || !bytes || !size || static_samplers) return;
    try {
        const auto digest = x2w::shader_digest({static_cast<const char*>(bytes), size});
        root->SetPrivateData(root_digest_id, static_cast<UINT>(digest.size()), digest.data());
    } catch (const std::exception&) {}
}

struct Key {
    std::string bytes;

    template<class T> void value(const T& item) { bytes.append(reinterpret_cast<const char*>(&item), sizeof(item)); }
    bool root(ID3D12RootSignature* signature)
    {
        std::array<char, 64> digest{};
        UINT size = static_cast<UINT>(digest.size());
        if (!signature || FAILED(signature->GetPrivateData(root_digest_id, &size, digest.data())) || size != digest.size()) return false;
        bytes.append(digest.data(), size);
        return true;
    }
    bool shader(const D3D12_SHADER_BYTECODE& stage, bool guarded = false)
    {
        value(stage.BytecodeLength);
        if (!stage.BytecodeLength) return true;
        if (!stage.pShaderBytecode || stage.BytecodeLength > (16u << 20)) return false;
        std::vector<char> copied;
        const char* payload = static_cast<const char*>(stage.pShaderBytecode);
        if (guarded) {
            copied.resize(stage.BytecodeLength);
            if (!x2w_local::guarded_memcpy(copied.data(), payload, copied.size(), true)) return false;
            payload = copied.data();
        }
        bytes += x2w::shader_digest({payload, stage.BytecodeLength});
        return true;
    }
    bool input_layout(const D3D12_INPUT_LAYOUT_DESC& layout)
    {
        value(layout.NumElements);
        if (layout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT ||
            (layout.NumElements && !layout.pInputElementDescs)) return false;
        for (UINT i = 0; i < layout.NumElements; ++i) {
            const auto& entry = layout.pInputElementDescs[i];
            if (!entry.SemanticName) return false;
            const auto chars = strnlen_s(entry.SemanticName, 128);
            if (!chars || chars == 128) return false;
            bytes.append(entry.SemanticName, chars + 1);
            value(entry.SemanticIndex);
            value(entry.Format);
            value(entry.InputSlot);
            value(entry.AlignedByteOffset);
            value(entry.InputSlotClass);
            value(entry.InstanceDataStepRate);
        }
        return true;
    }
    void blend(const D3D12_BLEND_DESC& state)
    {
        value(state.AlphaToCoverageEnable);
        value(state.IndependentBlendEnable);
        for (const auto& target : state.RenderTarget) {
            value(target.BlendEnable);
            value(target.LogicOpEnable);
            value(target.SrcBlend);
            value(target.DestBlend);
            value(target.BlendOp);
            value(target.SrcBlendAlpha);
            value(target.DestBlendAlpha);
            value(target.BlendOpAlpha);
            value(target.LogicOp);
            value(target.RenderTargetWriteMask);
        }
    }
    template<class Depth> void depth(const Depth& state)
    {
        value(state.DepthEnable);
        value(state.DepthWriteMask);
        value(state.DepthFunc);
        value(state.StencilEnable);
        value(state.StencilReadMask);
        value(state.StencilWriteMask);
        value(state.FrontFace);
        value(state.BackFace);
    }
    std::wstring name() const
    {
        const auto digest = x2w::shader_digest(bytes);
        return {digest.begin(), digest.end()};
    }
};

inline std::wstring graphics_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
{
    if (desc.StreamOutput.NumEntries || desc.StreamOutput.NumStrides || desc.CachedPSO.CachedBlobSizeInBytes) return {};
    Key key{"graphics-v1"};
    if (!key.root(desc.pRootSignature) || !key.shader(desc.VS) || !key.shader(desc.PS) || !key.shader(desc.DS) ||
        !key.shader(desc.HS) || !key.shader(desc.GS) || !key.input_layout(desc.InputLayout)) return {};
    key.value(desc.StreamOutput.RasterizedStream);
    key.blend(desc.BlendState);
    key.value(desc.SampleMask);
    key.value(desc.RasterizerState);
    key.depth(desc.DepthStencilState);
    key.value(desc.IBStripCutValue);
    key.value(desc.PrimitiveTopologyType);
    key.value(desc.NumRenderTargets);
    key.value(desc.RTVFormats);
    key.value(desc.DSVFormat);
    key.value(desc.SampleDesc);
    key.value(desc.NodeMask);
    key.value(desc.Flags);
    return key.name();
}

inline std::wstring compute_key(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc)
{
    if (desc.CachedPSO.CachedBlobSizeInBytes) return {};
    Key key{"compute-v1"};
    if (!key.root(desc.pRootSignature) || !key.shader(desc.CS)) return {};
    key.value(desc.NodeMask);
    key.value(desc.Flags);
    return key.name();
}

using StreamSize = std::size_t (*)(UINT);
inline std::wstring stream_key(const D3D12_PIPELINE_STATE_STREAM_DESC& desc, StreamSize size_of)
{
    Key key{"stream-v1"};
    const auto* data = static_cast<const char*>(desc.pPipelineStateSubobjectStream);
    for (std::size_t offset = 0; offset < desc.SizeInBytes;) {
        const auto* at = data + offset;
        const auto type = *reinterpret_cast<const UINT*>(at);
        const auto size = size_of(type);
        if (!size || size > desc.SizeInBytes - offset) return {};
        key.value(type);
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            if (!key.root(*reinterpret_cast<ID3D12RootSignature* const*>(at + 8))) return {};
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            if (!key.shader(*reinterpret_cast<const D3D12_SHADER_BYTECODE*>(at + 8), true)) return {};
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            if (reinterpret_cast<const D3D12_INPUT_LAYOUT_DESC*>(at + 8)->NumElements) return {};
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
            const auto& output = *reinterpret_cast<const D3D12_STREAM_OUTPUT_DESC*>(at + 8);
            if (output.NumEntries || output.NumStrides) return {};
            key.value(output.RasterizedStream);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            if (reinterpret_cast<const D3D12_CACHED_PIPELINE_STATE*>(at + 8)->CachedBlobSizeInBytes) return {};
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            key.blend(*reinterpret_cast<const D3D12_BLEND_DESC*>(at + 4));
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            key.depth(*reinterpret_cast<const D3D12_DEPTH_STENCIL_DESC*>(at + 4));
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: {
            const auto& state = *reinterpret_cast<const D3D12_DEPTH_STENCIL_DESC1*>(at + 4);
            key.depth(state);
            key.value(state.DepthBoundsTestEnable);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            key.bytes.append(at + sizeof(type), size - sizeof(type));
            break;
        default:
            return {}; // A pointer-bearing or unknown layout stays on CreatePipelineState.
        }
        offset += size;
    }
    return key.name();
}

struct LibraryFile {
    using Names = std::set<std::wstring, std::less<>>;
    static constexpr DWORD max_bytes = 128u << 20;
    static constexpr std::uint32_t max_names = 65536;
    static constexpr std::size_t name_bytes = 64;
    static constexpr std::size_t names_offset = 128;
    static constexpr char magic[] = "X2WPSO3";
    static constexpr std::size_t checksum_offset = sizeof(magic);
    static constexpr std::size_t count_offset = checksum_offset + 64;

    static std::size_t read(const std::vector<char>& bytes, Names& names)
    {
        if (bytes.size() <= names_offset || bytes.size() > max_bytes || std::memcmp(bytes.data(), magic, sizeof(magic))) return 0;
        std::uint32_t count;
        std::memcpy(&count, bytes.data() + count_offset, sizeof(count));
        if (!count || count > max_names) return 0;
        const std::size_t payload_offset = names_offset + count * name_bytes;
        if (payload_offset >= bytes.size()) return 0;
        const auto checksum = x2w::shader_digest({bytes.data() + count_offset, bytes.size() - count_offset});
        if (std::memcmp(bytes.data() + checksum_offset, checksum.data(), checksum.size())) return 0;

        Names parsed;
        for (const char* at = bytes.data() + names_offset; at < bytes.data() + payload_offset; at += name_bytes) {
            const std::string_view name(at, name_bytes);
            if (name.find_first_not_of("0123456789abcdef") != std::string_view::npos ||
                !parsed.emplace(name.begin(), name.end()).second) return 0;
        }
        names.swap(parsed);
        return payload_offset;
    }

    static std::size_t write_names(std::vector<char>& bytes, const Names& names, SIZE_T payload_size)
    {
        if (names.empty() || names.size() > max_names || !payload_size) return 0;
        for (const auto& name : names)
            if (name.size() != name_bytes || name.find_first_not_of(L"0123456789abcdef") != std::wstring::npos) return 0;
        const std::size_t payload_offset = names_offset + names.size() * name_bytes;
        if (payload_size > max_bytes - payload_offset) return 0;
        bytes.resize(payload_offset + payload_size);
        const auto count = static_cast<std::uint32_t>(names.size());
        std::memcpy(bytes.data() + count_offset, &count, sizeof(count));
        char* at = bytes.data() + names_offset;
        for (const auto& name : names)
            for (wchar_t ch : name) *at++ = static_cast<char>(ch);
        return payload_offset;
    }

    static void seal(std::vector<char>& bytes)
    {
        const auto checksum = x2w::shader_digest({bytes.data() + count_offset, bytes.size() - count_offset});
        std::memcpy(bytes.data(), magic, sizeof(magic));
        std::memcpy(bytes.data() + checksum_offset, checksum.data(), checksum.size());
    }
};

class Library {
public:
    explicit Library(ID3D12Device* device, const wchar_t* cache) : device_(device)
    {
        ComPtr<ID3D12Device1> version;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&version)))) return;
        const auto luid = device->GetAdapterLuid();
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 description{};
        wchar_t file[100]{};
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) && SUCCEEDED(adapter->GetDesc1(&description))) {
            swprintf_s(file, L"\\host-pso-v3-%08x-%08x-%08x-%08x-%08x.bin", description.VendorId,
                       description.DeviceId, description.SubSysId, description.Revision, description.Flags);
        } else {
            swprintf_s(file, L"\\host-pso-v3-luid-%08lx%08lx.bin", static_cast<unsigned long>(luid.HighPart),
                       static_cast<unsigned long>(luid.LowPart));
        }
        path_ = std::wstring(cache) + file;
        struct InputFile {
            HANDLE handle;
            ~InputFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        } input{CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
        LARGE_INTEGER size{};
        std::size_t payload_offset = 0;
        if (input.handle != INVALID_HANDLE_VALUE) {
            if (GetFileSizeEx(input.handle, &size) && size.QuadPart > LibraryFile::names_offset && size.QuadPart <= LibraryFile::max_bytes) {
                source_.resize(static_cast<std::size_t>(size.QuadPart));
                DWORD read = 0;
                if (ReadFile(input.handle, source_.data(), static_cast<DWORD>(source_.size()), &read, nullptr) &&
                    read == source_.size()) payload_offset = LibraryFile::read(source_, names_);
            }
            if (!payload_offset) {
                x2w_local::logf("x2w-draw host PSO library rejected (invalid file header or checksum); starting empty");
                std::vector<char>().swap(source_);
            }
        }
        const auto size_on_disk = source_.size();
        HRESULT hr = E_FAIL;
        if (payload_offset) {
            hr = version->CreatePipelineLibrary(source_.data() + payload_offset, size_on_disk - payload_offset,
                                                IID_PPV_ARGS(&library_));
            if (FAILED(hr)) {
                x2w_local::logf("x2w-draw host PSO library rejected (0x%08lx); starting empty", static_cast<unsigned long>(hr));
                std::vector<char>().swap(source_);
                names_.clear();
            }
        }
        if (FAILED(hr)) hr = version->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library_));
        if (SUCCEEDED(hr)) {
            library_.As(&streams_);
            x2w_local::logf("x2w-draw host PSO library loaded bytes=%zu stream=%u", source_.size(), streams_ ? 1u : 0u);
        }
    }

    ID3D12Device* device() const { return device_.Get(); }

    HRESULT load(const wchar_t* key, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out)
    {
        std::lock_guard guard(mutex_);
        return library_ && names_.count(key) ? library_->LoadGraphicsPipeline(key, &desc, IID_PPV_ARGS(out)) : E_NOINTERFACE;
    }
    HRESULT load(const wchar_t* key, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out)
    {
        std::lock_guard guard(mutex_);
        return library_ && names_.count(key) ? library_->LoadComputePipeline(key, &desc, IID_PPV_ARGS(out)) : E_NOINTERFACE;
    }
    HRESULT load(const wchar_t* key, const D3D12_PIPELINE_STATE_STREAM_DESC& desc, ID3D12PipelineState** out)
    {
        std::lock_guard guard(mutex_);
        return streams_ && names_.count(key) ? streams_->LoadPipeline(key, &desc, IID_PPV_ARGS(out)) : E_NOINTERFACE;
    }

    void store(const wchar_t* key, ID3D12PipelineState* pipeline)
    {
        std::lock_guard guard(mutex_);
        if (!library_ || at_limit_ || names_.size() == LibraryFile::max_names) return;
        // Allocate the name before mutating the driver library. A failed store leaves it unlisted.
        const auto [entry, added] = names_.emplace(key);
        if (!added) return;
        if (FAILED(library_->StorePipeline(key, pipeline))) {
            names_.erase(entry);
            return;
        }
        dirty_ = true;
        schedule_locked();
    }

private:
    ComPtr<ID3D12Device> device_;
    std::vector<char> source_; // The library may reference its input for its entire lifetime.
    ComPtr<ID3D12PipelineLibrary> library_;
    ComPtr<ID3D12PipelineLibrary1> streams_;
    LibraryFile::Names names_;
    std::wstring path_;
    std::mutex mutex_;
    bool scheduled_{}, dirty_{}, at_limit_{};

    static DWORD WINAPI checkpoint(void* context) noexcept
    {
        Sleep(1000); // Collect a burst of newly created PSOs into one write.
        auto& self = *static_cast<Library*>(context);
        try { self.save(); }
        catch (const std::exception&) {
            std::lock_guard guard(self.mutex_);
            self.scheduled_ = false;
        }
        return 0;
    }

    void schedule_locked()
    {
        if (scheduled_ || at_limit_) return;
        static const bool pinned = [] {
            HMODULE module{};
            return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&checkpoint), &module) != FALSE;
        }();
        if (pinned && QueueUserWorkItem(checkpoint, this, WT_EXECUTEDEFAULT)) scheduled_ = true;
    }

    void save()
    {
        std::vector<char> bytes;
        {
            std::lock_guard guard(mutex_);
            const auto size = library_->GetSerializedSize();
            if (!at_limit_ && size) {
                const auto payload_offset = LibraryFile::write_names(bytes, names_, size);
                if (!payload_offset) at_limit_ = true;
                else if (FAILED(library_->Serialize(bytes.data() + payload_offset, size))) bytes.clear();
            }
            dirty_ = false;
        }
        if (!bytes.empty()) {
            LibraryFile::seal(bytes);
            const auto temp = path_ + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                std::to_wstring(reinterpret_cast<std::uintptr_t>(this)) + L".tmp";
            HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                const bool complete = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                    written == bytes.size() && FlushFileBuffers(file);
                CloseHandle(file);
                if (complete && MoveFileExW(temp.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING))
                    x2w_local::logf("x2w-draw host PSO library saved bytes=%zu", bytes.size());
                else DeleteFileW(temp.c_str());
            }
        }
        std::lock_guard guard(mutex_);
        scheduled_ = false;
        if (dirty_) schedule_locked();
    }
};

inline Library* on_device(ID3D12Device* device)
{
    auto* cache = directory();
    if (!cache) return nullptr;
    static std::mutex mutex;
    // The worker and driver references live as long as the process, including
    // any deferred checkpoint. Unknown additional devices create normally.
    static auto* devices = new std::array<std::unique_ptr<Library>, 4>();
    std::lock_guard guard(mutex);
    for (auto& entry : *devices) {
        if (!entry) entry = std::make_unique<Library>(device, cache);
        if (entry->device() == device) return entry.get();
    }
    return nullptr;
}

template<class Desc, class MakeName, class Create>
HRESULT create(ID3D12Device* device, const Desc& desc, ID3D12PipelineState** out, MakeName name, Create compile)
{
    Library* library = nullptr;
    std::wstring key;
    try {
        if (directory()) key = name(desc);
        if (!key.empty()) library = on_device(device);
        ComPtr<ID3D12PipelineState> cached;
        if (library && SUCCEEDED(library->load(key.c_str(), desc, cached.GetAddressOf())) && cached) {
            static volatile LONG hits;
            if (x2w_local::first_calls(hits, 8)) x2w_local::logf("x2w-draw host PSO library hit");
            *out = cached.Detach();
            return S_OK;
        }
    } catch (const std::exception&) {}
    const auto hr = compile();
    if (library && SUCCEEDED(hr) && *out) {
        try { library->store(key.c_str(), *out); }
        catch (const std::exception&) {}
    }
    return hr;
}
#else
inline void remember_root(ID3D12RootSignature*, const void*, SIZE_T, bool) noexcept {}
#endif

inline HRESULT graphics(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out)
{
    const auto compile = [&] { return device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(out)); };
#ifdef X2W_NATIVE_SHADERS
    return create(device, desc, out, graphics_key, compile);
#else
    return compile();
#endif
}

inline HRESULT compute(ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out)
{
    const auto compile = [&] { return device->CreateComputePipelineState(&desc, IID_PPV_ARGS(out)); };
#ifdef X2W_NATIVE_SHADERS
    return create(device, desc, out, compute_key, compile);
#else
    return compile();
#endif
}

inline HRESULT stream(ID3D12Device2* device, const D3D12_PIPELINE_STATE_STREAM_DESC& desc, ID3D12PipelineState** out,
                      std::size_t (*size_of)(UINT))
{
    const auto compile = [&] { return device->CreatePipelineState(&desc, IID_PPV_ARGS(out)); };
#ifdef X2W_NATIVE_SHADERS
    return create(device, desc, out, [size_of](const auto& value) { return stream_key(value, size_of); }, compile);
#else
    (void)size_of;
    return compile();
#endif
}

} // namespace x2w_startup::host_pso
