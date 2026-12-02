// Slot 86 uses one desktop root assembled from both C++ lowerers' bindings.
struct NativeMesh86Bindings {
    struct Stage {
        std::vector<x2w::ComputeConstants> constants;
        std::vector<x2w::ComputeViewBinding> views;
        std::vector<unsigned> strides;
        UINT constants_parameter = UINT_MAX, constants_words = 0;
        UINT table_parameter = UINT_MAX, table_start = 0, map_slot = UINT_MAX;
    };
    struct DescriptorWords {
        UINT guest, parameter, bytes;
        std::vector<unsigned> records;
    };
    Stage mesh, pixel;
    std::vector<DescriptorWords> pixel_words;
    std::vector<x2w::MeshHeapRead> mesh_heap;
    std::vector<x2w::PixelHeapSpan> pixel_heap;
    UINT heap_prefix = 0, view_count = 0, sampler_parameter = UINT_MAX, mesh_sample_map_slot = UINT_MAX;
    UINT export_probe_parameter = UINT_MAX;
    bool mesh_texture_heap_d16 = false;
};

namespace {
D3D12_SRV_DIMENSION mesh86_srv_dimension(unsigned image_dimension)
{
    switch (image_dimension) {
    case 0: return D3D12_SRV_DIMENSION_TEXTURE1D;
    case 1: return D3D12_SRV_DIMENSION_TEXTURE2D;
    case 2: return D3D12_SRV_DIMENSION_TEXTURE3D;
    case 5: return D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    default: return D3D12_SRV_DIMENSION_UNKNOWN;
    }
}

std::pair<UINT, UINT> mesh86_mip_range(const D3D12_SHADER_RESOURCE_VIEW_DESC& view)
{
    switch (view.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: return {view.Texture1D.MostDetailedMip, view.Texture1D.MipLevels};
    case D3D12_SRV_DIMENSION_TEXTURE3D: return {view.Texture3D.MostDetailedMip, view.Texture3D.MipLevels};
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: return {view.Texture2DArray.MostDetailedMip, view.Texture2DArray.MipLevels};
    default: return {view.Texture2D.MostDetailedMip, view.Texture2D.MipLevels};
    }
}

x2w_startup::ComPtr<ID3D12RootSignature> make_native_mesh86_root(
    ID3D12Device* device, const std::vector<RootParameter>& guest, const x2w::NativeComputeShader& ms,
    const x2w::NativeComputeShader& ps, NativeMesh86Bindings& plan)
{
    using Kind = x2w::ComputeViewKind;
    std::vector<D3D12_ROOT_PARAMETER1> parameters;
    std::array<std::array<D3D12_DESCRIPTOR_RANGE1, 3>, 2> ranges{};
    const auto require = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    require(ms.samplers.empty(), "unexpected MS static sampler binding");
    plan.mesh_heap = ms.mesh_heap_reads;
    plan.mesh_texture_heap_d16 = ms.mesh_texture_heap_d16;
    plan.pixel_heap = ps.pixel_heap_spans;
    plan.mesh_texture_heap_d16 = ms.mesh_texture_heap_d16;
    for (const auto& read : plan.mesh_heap) {
        const auto last = UINT64{read.base} + read.mask;
        require(read.root_parameter < guest.size() && read.dword < guest[read.root_parameter].constants_count &&
                read.dword < 8 && read.shift < 32 && last < 1024, "unsupported MS typed heap selector");
        plan.heap_prefix = (std::max)(plan.heap_prefix, static_cast<UINT>(last) + 1);
    }
    plan.view_count = plan.heap_prefix;
    const auto stage = [&](NativeMesh86Bindings::Stage& target, const x2w::NativeComputeShader& shader, UINT stage_index) {
        const bool pixel = stage_index != 0;
        const auto visibility = pixel ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_MESH;
        target.constants = shader.constants;
        target.views = shader.bindings;
        for (const auto& source : shader.stride_sources) {
            require(!source.writable, "unexpected Mesh86 writable stride source");
            target.strides.push_back(source.shader_register);
        }
        UINT words = static_cast<UINT>(target.strides.size());
        for (const auto& entry : target.constants) {
            require(entry.root_parameter < guest.size() && entry.count && entry.count <= 8 &&
                    guest[entry.root_parameter].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                    entry.count <= guest[entry.root_parameter].constants_count, "invalid native Mesh86 root constants");
            words += entry.count;
        }
        if (words) {
            target.constants_words = (words + 3) & ~3u;
            require(target.constants_words <= 32, "too many native Mesh86 root constants");
            target.constants_parameter = static_cast<UINT>(parameters.size());
            D3D12_ROOT_PARAMETER1 parameter{};
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            parameter.ShaderVisibility = visibility;
            parameter.Constants = {0, 0, target.constants_words};
            parameters.push_back(parameter);
        }
        target.views.erase(std::remove_if(target.views.begin(), target.views.end(),
            [](const auto& view) { return view.kind == Kind::heap_sampler; }), target.views.end());
        for (UINT i = 0; i < target.views.size(); ++i) {
            const auto& view = target.views[i];
            const bool float_load = view.kind == Kind::float_2d_load_srv;
            const bool image = view.kind == Kind::texture_srv || view.kind == Kind::comparison_texture_srv ||
                float_load || (!pixel && view.kind == Kind::d16_load_srv);
            const bool indexed_raw = view.kind == Kind::indexed_raw_srv;
            const bool scalar = view.kind == Kind::buffer_srv || view.kind == Kind::raw_vector_srv ||
                view.kind == Kind::byte_window_srv || view.kind == Kind::root_buffer_srv || indexed_raw;
            // buffer_load_format_x from a V# in a descriptor table: one 32-bit component per element.
            const bool typed = view.kind == Kind::typed_buffer_srv && view.required_bytes == 4;
            const auto dimension = mesh86_srv_dimension(view.image_dimension);
            require(view.shader_register == i && view.root_parameter < guest.size() && (image || scalar || typed) &&
                    (!float_load || dimension == D3D12_SRV_DIMENSION_TEXTURE2D) &&
                    (!image || (dimension != D3D12_SRV_DIMENSION_UNKNOWN &&
                     (dimension != D3D12_SRV_DIMENSION_TEXTURE3D || view.kind == Kind::texture_srv))),
                    "unsupported native Mesh86 SRV shape");
            const auto type = guest[view.root_parameter].type;
            const bool table = type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            require(table ? !(view.byte_offset & 31) :
                    !image && !indexed_raw && !typed && !view.byte_offset &&
                    (type == D3D12_ROOT_PARAMETER_TYPE_SRV || type == D3D12_ROOT_PARAMETER_TYPE_CBV),
                    "invalid native Mesh86 SRV source");
            require(!indexed_raw || (view.array_count == 1 && view.required_bytes &&
                    !(view.required_bytes % 4) && view.required_bytes <= 2048),
                    "invalid native Mesh86 indexed raw SRV record stride");
        }
        const UINT count = static_cast<UINT>(target.views.size());
        const bool map = pixel ? shader.pixel_texture_heap_slot_map : shader.mesh_texture_heap_slot_map;
        const bool sample_map = !pixel && shader.mesh_texture_heap_sample_2d;
        if (!count && !map && !sample_map) return;
        target.table_start = plan.view_count;
        UINT range_count = 0;
        const auto range = [&](UINT size, UINT reg, UINT space, UINT offset) {
            ranges[stage_index][range_count++] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, size, reg, space,
                D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS, offset};
        };
        if (count) range(count, 0, 0, 0);
        if (map) {
            range(1, stage_index, 1, count);
            target.map_slot = target.table_start + count;
        }
        if (sample_map) {
            range(1, 1, 1, count + map);
            plan.mesh_sample_map_slot = target.table_start + count + map;
        }
        plan.view_count += count + map + sample_map;
        target.table_parameter = static_cast<UINT>(parameters.size());
        D3D12_ROOT_PARAMETER1 parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.ShaderVisibility = visibility;
        parameter.DescriptorTable = {range_count, ranges[stage_index].data()};
        parameters.push_back(parameter);
    };
    stage(plan.mesh, ms, 0);
    stage(plan.pixel, ps, 1);
    if (mesh_export_probe_enabled()) {
        D3D12_ROOT_PARAMETER1 parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_MESH;
        parameter.Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        plan.export_probe_parameter = static_cast<UINT>(parameters.size());
        parameters.push_back(parameter);
    }
    for (const auto& [guest_root, offset] : ps.pixel_descriptor_records) {
        require(guest_root < guest.size() && guest[guest_root].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                offset < 2u << 20, "invalid native Mesh86 numeric descriptor span");
        auto entry = std::find_if(plan.pixel_words.begin(), plan.pixel_words.end(),
                                  [guest_root](const auto& value) { return value.guest == guest_root; });
        if (entry == plan.pixel_words.end()) {
            D3D12_ROOT_PARAMETER1 parameter{};
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            parameter.Descriptor = {guest_root, 2, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
            plan.pixel_words.push_back({guest_root, static_cast<UINT>(parameters.size()), 0, {}});
            parameters.push_back(parameter);
            entry = std::prev(plan.pixel_words.end());
        }
        entry->bytes = (std::max)(entry->bytes, offset + 32);
        entry->records.push_back(offset);
    }
    require(plan.pixel_words.size() == ps.pixel_descriptor_word_tables.size(), "missing numeric descriptor metadata");
    std::vector<D3D12_STATIC_SAMPLER_DESC> static_samplers;
    for (const auto& source : ps.samplers) {
        auto sampler = x2w_startup::decode_sampler(source.words, static_cast<UINT>(static_samplers.size()),
                                                    source.comparison, source.explicit_lod);
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        static_samplers.push_back(sampler);
    }
    const D3D12_DESCRIPTOR_RANGE1 sampler_range{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
        x2w_startup::translated_sampler_count, 0, 1, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    if (ms.sampler_heap || ps.sampler_heap) {
        plan.sampler_parameter = static_cast<UINT>(parameters.size());
        D3D12_ROOT_PARAMETER1 parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.ShaderVisibility = !ms.sampler_heap ? D3D12_SHADER_VISIBILITY_PIXEL :
            ps.sampler_heap ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_MESH;
        parameter.DescriptorTable = {1, &sampler_range};
        parameters.push_back(parameter);
    }
    const bool direct = plan.heap_prefix || plan.mesh.map_slot != UINT_MAX ||
        plan.pixel.map_slot != UINT_MAX || plan.mesh_sample_map_slot != UINT_MAX;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC source{};
    source.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    source.Desc_1_1 = {static_cast<UINT>(parameters.size()), parameters.data(),
        static_cast<UINT>(static_samplers.size()), static_samplers.data(),
        direct ? D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED : D3D12_ROOT_SIGNATURE_FLAG_NONE};
    x2w_startup::ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeVersionedRootSignature(&source, &blob, &error)))
        throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "native Mesh86 root serialization");
    x2w_startup::ComPtr<ID3D12RootSignature> root;
    if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))))
        throw std::runtime_error("native Mesh86 desktop root creation failed");
    x2w_startup::host_pso::remember_root(root.Get(), blob->GetBufferPointer(), blob->GetBufferSize(), !static_samplers.empty());
    return root;
}

ID3D12PipelineState* create_native_mesh86(Mesh86Request& request, const std::vector<unsigned char>& root_blob,
    const std::vector<RootParameter>& guest, const wchar_t* cache_path, u64 key,
    char* why, std::size_t why_size, IndirectGraphicsPipeline& graphics)
{
    wchar_t sdk[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(L"X2W_NATIVE_SHADERS", sdk, MAX_PATH);
    if (!length || length >= MAX_PATH || request.ps.empty() || guest.size() > 16) return nullptr;
    const bool quad = x2w_local::env_on("X2W_NATIVE_MESH86_QUAD");
    static std::map<std::pair<u64, bool>, std::string> failures;
    const auto variant = std::make_pair(key, quad);
    if (const auto hit = failures.find(variant); hit != failures.end()) {
        std::snprintf(why, why_size, "%s", hit->second.c_str());
        return nullptr;
    }
    try {
        x2w_startup::ComPtr<ID3D12VersionedRootSignatureDeserializer> parser;
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* signature = nullptr;
        if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(root_blob.data(), root_blob.size(), IID_PPV_ARGS(&parser))) ||
            FAILED(parser->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &signature)))
            throw std::runtime_error("guest root could not be decoded");
        const auto& layout = signature->Desc_1_1;
        auto ms = x2w::translate_mesh_container({request.ms.begin(), request.ms.end()}, true, true,
                                                mesh_export_probe_enabled(), true);
        if (ms.sampler_heap && !(layout.Flags & D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED))
            throw std::runtime_error("MS sampler heap is absent from the guest root signature");
        auto ps = x2w::translate_graphics_container({request.ps.begin(), request.ps.end()}, true, &layout, quad, true);
        if (ps.pixel_wave32_reduction_comparison) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
            if (FAILED(device_of(the_device)->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof(waves))) ||
                !waves.WaveOps || waves.WaveLaneCountMin != 32 || waves.WaveLaneCountMax != 32)
                throw std::runtime_error("native Mesh86 pixel reduction comparison requires a 32-lane adapter");
        }
        x2w::validate_raster_link(ms, ps);
        auto plan = std::make_shared<NativeMesh86Bindings>();
        auto root = make_native_mesh86_root(device_of(the_device), guest, ms, ps, *plan);
        auto compiler = x2w::ShaderDxilCompiler::runtime_worker(sdk);
        const auto cache = std::filesystem::path(cache_path).parent_path();
        const auto mesh = compiler.compile(ms.dxil_ir, L"ms_6_6", cache, x2w::ShaderSourceFormat::dxil_ir);
        const auto pixel = compiler.compile(ps.dxil_ir, L"ps_6_6", cache, x2w::ShaderSourceFormat::dxil_ir);
        const D3D12_SHADER_BYTECODE mesh_code{mesh.dxil.data(), mesh.dxil.size()};
        const D3D12_SHADER_BYTECODE pixel_code{pixel.dxil.data(), pixel.dxil.size()};
        const UINT tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
        std::memcpy(request.stream.data() + request.ms_offset, &tag, sizeof(tag));
        std::memcpy(request.stream.data() + request.ms_offset + 8, &mesh_code, sizeof(mesh_code));
        std::memcpy(request.stream.data() + request.ps_offset + 8, &pixel_code, sizeof(pixel_code));
        std::memcpy(request.stream.data() + request.root_offset + 8, &request.root, sizeof(request.root));
        const D3D12_PIPELINE_STATE_STREAM_DESC desktop{request.stream.size(), request.stream.data()};
        bool compute = false;
        ID3D12RootSignature* pipeline_root = nullptr;
        auto* pso = build_stream_pipeline(&desktop, why, why_size, compute, graphics, pipeline_root, root.Get(), true);
        if (!pso) throw std::runtime_error(why);
        graphics.native_mesh86 = std::move(plan);
        graphics.texture_map_root = std::move(root);
        graphics.texture_map_guest_root = static_cast<ID3D12RootSignature*>(request.root->own().real);
        static LONG created;
        if (first_calls(created, 32))
            log("x2w-mesh86 native %016llx: PSO created, MS SRVs=%zu PS SRVs=%zu quad_vote=%d",
                key, ms.bindings.size(), ps.bindings.size(), ps.pixel_quad_coverage_branch);
        return pso;
    } catch (const std::exception& error) {
        std::snprintf(why, why_size, "slot86 native %016llx: %s", key, error.what());
        if (failures.size() < 4096) failures.try_emplace(variant, why);
        static LONG refused;
        if (first_calls(refused, 24)) log("x2w-mesh86 %s", why);
        return nullptr;
    }
}
} // namespace

namespace {
struct Mesh86Texture {
    Wrapper* owner = nullptr;
    ID3D12Resource* resource = nullptr;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    bool rgb9e5_alias = false;
};

bool mesh86_texture(const UINT* words, Mesh86Texture& texture)
{
    ViewRecord record{};
    if (words[0] != view_token_magic || !token_view(words, record) || record.slot != 18 ||
        record.desc_bytes < ViewRecord::srv_desc_bytes) return false;
    texture.view = {};
    std::memcpy(&texture.view, record.desc, ViewRecord::srv_desc_bytes);
    texture.view.Format = desktop_format(texture.view.Format);
    texture.rgb9e5_alias = (record.flags & ViewRecord::rgb9e5_alias) != 0;
    texture.owner = record.resource ? as_wrapper(reinterpret_cast<const void*>(record.resource)) : nullptr;
    return !record.resource || (texture.owner && texture.owner->own().kind == resource_kind);
}

bool mesh86_table_texture(const Pass& pass, const UINT (&words)[8], Mesh86Texture& texture)
{
    if (mesh86_texture(words, texture)) return true;
    UINT descriptor[8];
    return read_title_heap_reference(pass, words, descriptor) &&
        mesh86_texture(descriptor, texture);
}

const UINT* mesh86_table_buffer_record(const Pass& pass, const UINT (&words)[8], UINT (&descriptor)[8])
{
    if (!read_title_heap_reference(pass, words, descriptor)) return words;
    // Resolve one logical heap reference. The destination must contain a
    // buffer view token or a live native descriptor, never another index.
    return descriptor[0] == view_token_magic || (descriptor[2] && (descriptor[0] || (descriptor[1] & 0xffffu)))
        ? descriptor : nullptr;
}

// A dword-only shader read can use a typed view of the same bytes as an
// identity-mapped raw buffer or a buffer with one dword per structure.
IndirectBufferView mesh86_heap_dword(Wrapper* self, const UINT (&words)[8], Mesh86Texture& decoded,
                                    const char*& reason)
{
    if (words[0] == view_token_magic) {
        if (!mesh86_texture(words, decoded) || decoded.view.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
            reason = "heap dword token is not a buffer SRV";
            return {};
        }
        const auto& desc = decoded.view;
        const auto& buffer = desc.Buffer;
        const bool raw = desc.Format == DXGI_FORMAT_R32_TYPELESS &&
            buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW && !buffer.StructureByteStride;
        const bool typed = desc.Format == DXGI_FORMAT_R32_UINT &&
            buffer.Flags == D3D12_BUFFER_SRV_FLAG_NONE && !buffer.StructureByteStride;
        const bool structured = desc.Format == DXGI_FORMAT_UNKNOWN &&
            buffer.Flags == D3D12_BUFFER_SRV_FLAG_NONE && buffer.StructureByteStride == sizeof(UINT);
        if ((!raw && !typed && !structured) ||
            desc.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) {
            reason = "heap SRV does not expose identity-mapped dwords";
            return {};
        }
        if (!decoded.owner) return {nullptr, 0, 16, 0, true, 3};
    } else if (std::any_of(std::begin(words), std::end(words), [](UINT word) { return word != 0; }) &&
               (words[3] & 0xfffu) != 0xfacu) {
        reason = "hardware heap descriptor uses another component map";
        return {};
    }
    auto view = indirect_table_buffer(self, words, false, &reason, 16u << 20, 4, true, false,
                                      nullptr, nullptr, nullptr, InputBufferUse::mesh86_material);
    if (reason || view.source == 3) return view;
    if (words[0] != view_token_magic && view.stride != sizeof(UINT)) {
        reason = "hardware heap descriptor does not step by one dword";
        return {};
    }
    view.stride = sizeof(UINT);
    return view;
}

void trace_mesh86_view_refusal(u64 key, unsigned stage, UINT slot, UINT root, UINT offset,
                              D3D12_SRV_DIMENSION expected, const UINT* words,
                              const Mesh86Texture& decoded, const char* reason)
{
    static const bool trace = x2w_local::env_on("X2W_D3D12_TRACE_DIRECT_MESH");
    if (!trace) return;
    // Called under draw_lock. Keep the first occurrence of each binding and failure.
    using Failure = std::tuple<u64, unsigned, UINT, UINT, UINT, const char*>;
    static std::vector<Failure> reported;
    const Failure failure{key, stage, slot, root, offset, reason};
    if (reported.size() >= 48 || std::find(reported.begin(), reported.end(), failure) != reported.end()) return;
    reported.push_back(failure);
    const auto& guest = decoded.view;
    const auto buffer = guest.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ? guest.Buffer : D3D12_BUFFER_SRV{};
    const auto host = decoded.resource ? decoded.resource->GetDesc() : D3D12_RESOURCE_DESC{};
    log("x2w-mesh86 view refused mesh86=%016llx stage=%s slot=%u root=%u table_offset=0x%x "
        "descriptor=%08x,%08x,%08x,%08x expected_dim=%u view_dim=%u view_format=%u mapping=0x%x "
        "first=%llu elements=%u stride=%u flags=%u resource_dim=%u resource_format=%u reason=%s",
        key, stage == 2 ? "heap" : stage == 1 ? "pixel" : "mesh", slot, root, offset,
        words[0], words[1], words[2], words[3], static_cast<UINT>(expected), static_cast<UINT>(guest.ViewDimension),
        static_cast<UINT>(guest.Format), guest.Shader4ComponentMapping, buffer.FirstElement, buffer.NumElements,
        buffer.StructureByteStride, static_cast<UINT>(buffer.Flags), static_cast<UINT>(host.Dimension),
        static_cast<UINT>(host.Format), reason);
}

// Typed views keep their logical extents and relative mip levels. The
// numerical descriptor reads in the lowerer use those fields independently
// of the D3D12 view handle. Addresses and formats do not enter the projection.
std::array<UINT, 3> mesh86_image_words(const Mesh86Texture& texture)
{
    if (!texture.resource) return {};
    const auto resource = texture.resource->GetDesc();
    const auto [base, levels] = mesh86_mip_range(texture.view);
    const UINT width = static_cast<UINT>((std::max)(UINT64{1}, resource.Width >> base)) - 1;
    const UINT height = (std::max)(1u, resource.Height >> base) - 1;
    const UINT last = (std::min)(levels, UINT{resource.MipLevels} - base) - 1;
    return {(width & 3) << 30, (width >> 2) | (height << 14), (last & 15) << 16};
}

const char* mesh86_realize_texture(Wrapper* self, Mesh86Texture& texture, UINT64 backing_limit = UINT64_MAX)
{
    if (!texture.owner) return nullptr;
    if (texture.owner->own().deferred_slot133_texture &&
        !slot133_texture_backing(texture.owner, true, Slot133TextureUse::other, backing_limit))
        return "deferred texture backing is unavailable";
    if (!texture.owner->own().tiled_address_srv && !retire_hold(self, texture.owner))
        return "texture view names a retired resource";
    texture.resource = texture.rgb9e5_alias ? record_rgb9e5_alias(self, texture.owner) : sampled_address_texture(texture.owner);
    if (!texture.resource) return "texture view has no desktop resource";
    const auto resource = texture.resource->GetDesc();
    auto& view = texture.view;
    const bool one = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D;
    const bool array = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    const bool volume = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D;
    const auto expected_dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D :
        one ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    const auto [base, levels] = mesh86_mip_range(view);
    if (resource.Dimension != expected_dimension ||
        resource.SampleDesc.Count != 1 || (resource.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
        return "desktop resource dimension, samples or flags differ from the texture view";
    if (x2w_startup::packed_target_format(view.Format)) {
        const auto verdict = x2w_startup::packed_view(view.Format, resource.Format,
                                                     x2w_startup::packed_stand_in_of(texture.resource));
        if (verdict == x2w_startup::PackedView::refused) return "packed texture view has no compatible desktop format";
        if (verdict == x2w_startup::PackedView::stand_in) view.Format = resource.Format;
    }
    const bool depth_view = view.Format == DXGI_FORMAT_D32_FLOAT || view.Format == DXGI_FORMAT_D16_UNORM ||
                            view.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || view.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (view.Format == DXGI_FORMAT_UNKNOWN || depth_view || x2w_startup::is_typeless(view.Format) ||
        (view.Format != resource.Format && (!x2w_startup::is_typeless(resource.Format) ||
         !x2w_startup::compatible_formats(view.Format, resource.Format))))
        return "texture view format does not match its desktop resource";
    const UINT stencil_plane = view.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
                               view.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    if (!one && !volume && (array ? view.Texture2DArray.PlaneSlice : view.Texture2D.PlaneSlice) != stencil_plane)
        return "texture plane does not match its view format";
    if (!mesh86_component_mapping(view.Shader4ComponentMapping)) return "texture component mapping is invalid";
    if (base >= resource.MipLevels || !levels || (levels != UINT_MAX && levels > resource.MipLevels - base))
        return "texture view mip range exceeds the desktop resource";
    if (array ? (!view.Texture2DArray.ArraySize || view.Texture2DArray.FirstArraySlice >= resource.DepthOrArraySize ||
                 view.Texture2DArray.ArraySize > resource.DepthOrArraySize - view.Texture2DArray.FirstArraySlice)
              : !volume && resource.DepthOrArraySize != 1)
        return "texture view array range exceeds the desktop resource";
    return nullptr;
}

D3D12_SHADER_RESOURCE_VIEW_DESC mesh86_null_texture(D3D12_SRV_DIMENSION dimension, bool compare = false)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC view{compare ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM,
        dimension, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    switch (dimension) {
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: view.Texture2DArray = {0, 1, 0, 1, 0, 0.f}; break;
    case D3D12_SRV_DIMENSION_TEXTURE3D: view.Texture3D.MipLevels = 1; break;
    case D3D12_SRV_DIMENSION_TEXTURE2D: view.Texture2D.MipLevels = 1; break;
    default: view.Texture1D.MipLevels = 1; break;
    }
    return view;
}

// The 32-byte table record of one material texture, checked before anything is bound or uploaded. An all-zero
// record is a typed null. The frontend declares every table texture with a float result (Texture2D<float4> with
// textureLoad.f32 or a sample), so an integer view would bind an SRV the shader cannot read.
const char* mesh86_table_texture(const UINT (&words)[8], D3D12_SRV_DIMENSION dimension, bool compare,
                                 Mesh86Texture& texture, bool d16_load = false)
{
    if (std::all_of(std::begin(words), std::end(words), [](UINT word) { return !word; })) {
        texture.view = mesh86_null_texture(dimension, compare);
        return nullptr;
    }
    if (!mesh86_texture(words, texture) || texture.view.ViewDimension != dimension)
        return "native Mesh86 material texture does not resolve to the expected SRV";
    // The stencil plane of a depth-stencil texture is an integer view too.
    const auto format = texture.view.Format;
    if (integer_uav_format(format) || format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
        format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
        return "native Mesh86 material texture has an integer format";
    if (d16_load && x2w_startup::d16_srv_mode(format) != x2w_startup::D16SrvMode::float_exact)
        return "native Mesh86 D16 table image requires a float-exact SRV format";
    return nullptr;
}

x2w_upload::Allocation mesh86_upload(Wrapper* list, UINT64 bytes)
{
    auto* data = allocate_list_upload(list, bytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT,
        x2w_budget::UploadOrigin::mesh86_slot148);
    return data ? list_upload_range(list, reinterpret_cast<u64>(data), bytes) : x2w_upload::Allocation{};
}

// The descriptor map contains indices relative to each draw's private
// descriptor heap. Equal map bytes can be reused even if the descriptors
// (and the resources at those indices) differ between the draws.
struct Mesh86SlotMapUpload {
    x2w_startup::ComPtr<ID3D12Resource> resource;
    UINT64 offset = 0;
};

template <typename Map, typename Write>
Mesh86SlotMapUpload mesh86_immutable_map(Wrapper* list, ID3D12Device* device, Map& map, Write write,
                                         bool& reused)
{
    // Entries are accessed under draw_lock. A recording retains its own
    // resource, which never enters the recyclable guest upload arena.
    static x2w_startup::TextureSlotMapCache<Map, x2w_startup::ComPtr<ID3D12Resource>> cache;
    auto cached = cache.get(device, map, [&](const Map& content) -> x2w_startup::ComPtr<ID3D12Resource> {
        x2w_upload::Page page;
        if (FAILED(x2w_upload::make_page(device, content.bytes(), page, nullptr,
                x2w_budget::UploadOrigin::mesh86_map))) return {};
        write(page.cpu, content);
        return std::move(page.resource);
    }, reused);
    if (cached) return {std::move(cached), 0};
    // Keep the guest arena's pressure recovery available if a dedicated
    // resource cannot be created. An arena slice is never cached.
    const auto fallback = mesh86_upload(list, map.bytes());
    if (!fallback.resource) return {};
    write(reinterpret_cast<unsigned char*>(fallback.cpu), map);
    return {x2w_startup::ComPtr<ID3D12Resource>(fallback.resource), fallback.offset};
}

UploadReservation stage_mesh86_snapshot(Wrapper* list, u64 address, std::vector<unsigned char> data)
{
    static std::mutex mutex;
    static std::unordered_map<u64, FrameCopy> copies;
    static u64 cached_bytes = 0;
    constexpr u64 cache_limit = max_snapshot_pool_bytes / 4;
    const std::lock_guard lock(mutex);
    const auto bytes = data.size();
    const u64 key = address * 1099511628211ull ^ bytes;
    const auto found = copies.find(key);
    if (found != copies.end() && found->second.address == address && found->second.content == data) {
        const auto& slice = found->second.slice;
        x2w_startup::ExclusiveNoteLock allocator(allocator_lock);
        for (unsigned i = 0; i < snapshot_chunks.size(); ++i) {
            auto& chunk = snapshot_chunks[i];
            if (chunk.resource == slice.resource && chunk.generation == slice.generation) {
                // Immutable slices can serve later frames while their chunk generation is live.
                chunk.hold(list->own().upload_chunks, snapshot_chunk_base + i);
                return slice;
            }
        }
    }
    const auto slice = reserve_upload_ring(list, bytes, true);
    if (!slice.mapped) return {};
    std::memcpy(slice.mapped, data.data(), bytes);
    if (bytes <= cache_limit) {
        auto replaced = found != copies.end() ? found->second.content.size() : 0;
        if (bytes > cache_limit - (cached_bytes - replaced)) {
            copies.clear();
            cached_bytes = 0;
            replaced = 0;
        }
        try {
            copies.insert_or_assign(key, FrameCopy{address, slice, std::move(data)});
            cached_bytes = cached_bytes - replaced + bytes;
        } catch (const std::bad_alloc&) {
            // This recording still owns its immutable upload slice.
        }
    }
    return slice;
}

IndirectBufferView mesh86_xmem_root_snapshot(Wrapper* self, u64 address, UINT minimum, bool bounded,
                                           const char*& reason, bool* tracked = nullptr) try
{
    constexpr UINT page_bytes = 64u << 10;
    const HMODULE module = GetModuleHandleW(L"xmem.dll");
    const auto read_snapshot = module ? reinterpret_cast<X2WXMemReadSnapshot>(
        GetProcAddress(module, "x2w_xmem_read_snapshot_ranges")) : nullptr;
    const auto mapped_tail = module && !bounded ? reinterpret_cast<X2WXMemMappedRunTail>(
        GetProcAddress(module, "x2w_xmem_mapped_run_tail")) : nullptr;
    const u64 page_tail = page_bytes - address % page_bytes;
    const u64 extent = mapped_tail ? (std::max)(page_tail, static_cast<u64>(mapped_tail(address))) : page_tail;
    const u64 bytes = bounded ? minimum : (std::min)(extent, max_snapshot_pool_bytes / 4);
    if (bytes < minimum || bytes > max_snapshot_pool_bytes / 4 || bytes % 4 || address % 4 ||
        address_resource_overlap(address, bytes)) {
        reason = "Mesh86 XMem root SRV has an invalid or overlapping range";
        return {};
    }
    if (!read_snapshot) {
        reason = "Mesh86 root SRV has no validated XMem mapping";
        return {};
    }
    using Span = X2WXMemSnapshotAliases::Span;
    constexpr std::size_t aliases_per_page = x2w_xmem_tracked_views - 1;
    std::array<Span, 2 * aliases_per_page> small_aliases{};
    const std::size_t pages = (address % page_bytes + bytes + page_bytes - 1) / page_bytes;
    std::vector<Span> large_aliases;
    if (pages > 2) large_aliases.resize(pages * aliases_per_page);
    X2WXMemSnapshotAliases aliases{large_aliases.empty() ? small_aliases.data() : large_aliases.data(),
                                   large_aliases.empty() ? small_aliases.size() : large_aliases.size()};
    std::vector<unsigned char> data(static_cast<std::size_t>(bytes));
    const bool read = read_snapshot(data.data(), address, data.size(), TRUE, &aliases);
    if (tracked) *tracked = aliases.tracked;
    if (!read) {
        reason = "Mesh86 root SRV has no validated XMem mapping";
        return {};
    }
    for (std::size_t i = 0; i < aliases.count; ++i) {
        if (address_resource_overlap(aliases.spans[i].address, aliases.spans[i].bytes)) {
            reason = "Mesh86 XMem root SRV alias overlaps a live resource";
            return {};
        }
    }
    const auto slice = stage_mesh86_snapshot(self, address, std::move(data));
    if (!slice.mapped) {
        reason = "Mesh86 XMem root SRV snapshot could not be staged";
        return {};
    }
    reason = nullptr;
    return {slice.resource, slice.offset, bytes, 0, true, 0, address};
} catch (const std::bad_alloc&) {
    reason = "Mesh86 XMem root SRV snapshot could not be staged";
    return {};
}

IndirectBufferView mesh86_material_buffer(Wrapper* self, const Pass& pass, const x2w::ComputeViewBinding& view,
                                         const char*& reason, UINT (&words)[8])
{
    const auto kind = (*pass.root)[view.root_parameter].type;
    const auto minimum = (std::max)(4u, view.required_bytes);
    constexpr u64 raw_limit = u64{4} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP;
    if (kind != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        const auto address = pass.root_address[view.root_parameter];
        if (!address || address >> 48) {
            reason = "unbound or invalid root buffer address";
            return {};
        }
        if (auto allocation = list_upload_range(self, address, minimum, true); allocation.resource)
            return {allocation.resource, allocation.offset, allocation.bytes, 0, true, 0, address};
        auto range = placed_buffer_range(self->own().list_device, address, minimum);
        if (!range.reject && range.owner && range.owner->own().real) {
            auto* backing = static_cast<ID3D12Resource*>(range.owner->own().real);
            const auto offset = address - reinterpret_cast<u64>(range.owner->own().title_memory);
            const auto width = backing->GetDesc().Width;
            if (offset < width && width - offset <= UINT_MAX) {
                const UINT placed_words[]{static_cast<UINT>(address), static_cast<UINT>(address >> 32),
                                          static_cast<UINT>(width - offset), 0};
                // A root SRV has no encoded size. Its dynamic loads can use the
                // entire proven tail of the placed buffer, with the same
                // producer and submit-time refresh rules as table SRVs.
                const auto resolved = indirect_table_buffer(self, placed_words, false, &reason, raw_limit,
                    D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, kind == D3D12_ROOT_PARAMETER_TYPE_SRV,
                    false, nullptr, nullptr, nullptr, InputBufferUse::mesh86_material);
                if (resolved.bytes) return resolved;
            }
        }
        // A committed buffer has title memory but is never in the placement index, so the two
        // lookups above see no owner. Resolve it through the live resource index instead of
        // copying unrelated bytes, and keep the view inside that resource's own range.
        ID3D12Resource* settled = nullptr;
        u64 settled_offset = 0, bytes = 0;
        bool address_only = false;
        if (!range.owner && !range.reject && committed_root_srv(self, address, minimum, settled, settled_offset,
                                                                  bytes, address_only)) {
            D3D12_HEAP_PROPERTIES properties{};
            D3D12_HEAP_FLAGS flags{};
            const bool upload = !settled ||
                (SUCCEEDED(settled->GetHeapProperties(&properties, &flags)) && properties.Type == D3D12_HEAP_TYPE_UPLOAD);
            if (upload && address_only) {
                // Slot 70 can publish a CPU upload as an address-only SRV. A
                // later root binding of that address must use the current bytes.
                // An XMem alias that is unsafe to snapshot must stay refused.
                if (bytes <= max_snapshot_pool_bytes / 4) {
                    bool tracked = false;
                    const auto snapshot = mesh86_xmem_root_snapshot(self, address, static_cast<UINT>(bytes), true,
                                                                   reason, &tracked);
                    if (snapshot.resource || tracked) return snapshot;
                }
                x2w_startup::PlacedBufferRange memory{};
                if (bytes > max_snapshot_pool_bytes / 4 || address_resource_overlap(address, bytes) ||
                    !x2w_startup::measure_placed_buffer(reinterpret_cast<void*>(address), bytes, memory) ||
                    !memory.covered || memory.type != MEM_PRIVATE) {
                    reason = "address-only root SRV has no safe CPU snapshot";
                    return {};
                }
                reason = nullptr;
                return {nullptr, 0, bytes, 0, true, IndirectBufferView::address_srv_snapshot, address};
            }
            reason = nullptr;
            return {settled, settled_offset, bytes, 0, upload, 0, address};
        }
        if (kind != D3D12_ROOT_PARAMETER_TYPE_CBV) {
            if (!range.owner && !range.reject && kind == D3D12_ROOT_PARAMETER_TYPE_SRV &&
                view.kind == x2w::ComputeViewKind::root_buffer_srv &&
                (view.bounded_root_read || mesh86_material_refresh_on()) && !list_upload_range(self, address, 1).resource)
                return mesh86_xmem_root_snapshot(self, address, minimum, view.bounded_root_read, reason);
            if (!reason) reason = range.reject ? "root SRV crosses the placed buffer end" : "root SRV has no mapped buffer";
            return {};
        }
        // Root CBVs in CPU-backed guest memory have no descriptor size.
        // Snapshot the known scalar load range from the translated stage.
        reason = nullptr;
        return {nullptr, 0, (minimum + 3) & ~3u, 0, true, 2, address};
    }
    const auto& table = pass.view_tables[view.root_parameter];
    const auto record = table.record(view.byte_offset, sizeof(words));
    if (!record || !copy_title_bytes(words, reinterpret_cast<const void*>(record), sizeof(words))) {
        reason = record ? "material buffer descriptor memory is unreadable" : "material buffer descriptor is outside its table";
        return {};
    }
    UINT descriptor[8]{};
    const auto* input = mesh86_table_buffer_record(pass, words, descriptor);
    if (!input) {
        reason = "material heap slot does not contain a buffer descriptor";
        return {};
    }
    return indirect_table_buffer(self, input, false, &reason, raw_limit,
                                 D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, true, view.requires_identity_dst_sel,
                                 nullptr, nullptr, nullptr, InputBufferUse::mesh86_material,
                                 false, nullptr, nullptr, true);
}

const char* mesh86_material_range_refusal(const IndirectBufferView& view, const x2w::ComputeViewBinding& binding,
                                         bool table)
{
    // The physical descriptor table keeps buffer bounds checks on scalar reads.
    if (view.source == 3 || (table && binding.kind == x2w::ComputeViewKind::buffer_srv) ||
        view.bytes >= binding.required_bytes) return nullptr;
    return "material buffer is smaller than the shader's minimum read";
}

void trace_mesh86_material_table(Wrapper* self, const Pass& pass, u64 key, unsigned stage,
                                  const x2w::ComputeViewBinding& binding, const UINT (&words)[8],
                                  const char* refusal)
{
    static const u64 selected = probe_key("X2W_D3D12_MESH_VIEW_KEY");
    if (!selected || selected != key || !pass.root || binding.root_parameter >= pass.root->size() ||
        binding.root_parameter >= std::size(pass.view_tables) ||
        (*pass.root)[binding.root_parameter].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        return;
    const auto& table = pass.view_tables[binding.root_parameter];
    const u64 entry = table.record(binding.byte_offset, sizeof(words));
    UINT table_matches = 0;
    u64 table_heap = 0, table_gpu = 0, table_desktop_entry = 0;
    {
        TableReadLock tables;
        for (const auto& heap : heap_infos()) {
            if (!table.address || !heap.title_cpu || heap.type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !heap.desktop_gpu ||
                table.address < heap.title_cpu || !heap.increment) continue;
            const auto offset = table.address - heap.title_cpu;
            const auto span = u64{heap.logical_count} * heap.increment;
            if (offset >= span || offset % heap.increment || table.bytes > span - offset) continue;
            table_heap = heap.wrapper;
            table_gpu = heap.desktop_gpu + offset;
            if (heap.desktop_cpu && entry >= heap.title_cpu &&
                (entry - heap.title_cpu) / heap.increment < heap.count && (entry - heap.title_cpu) % heap.increment == 0)
                table_desktop_entry = heap.desktop_cpu + entry - heap.title_cpu;
            ++table_matches;
        }
    }

    // Word zero is only a candidate index. Copy the bound slot for comparison
    // without substituting it for the original table record.
    UINT candidate[8]{}, table_again[8]{}, candidate_again[8]{};
    const auto logical = words[0];
    const bool plausible_index = logical && logical != view_token_magic && logical < pass.mesh_heap_slots;
    const auto candidate_entry = plausible_index
        ? pass.title_view_heap.record(u64{logical} * pass.mesh_heap_increment, sizeof(candidate)) : 0;
    const bool found = plausible_index && read_title_heap_record(pass, logical, candidate);
    const bool table_stable = read_title_view_record(table, binding.byte_offset, table_again) &&
        !std::memcmp(words, table_again, sizeof(words));
    const bool candidate_stable = found && read_title_heap_record(pass, logical, candidate_again) &&
        !std::memcmp(candidate, candidate_again, sizeof(candidate));
    const bool exact_tail = found && !std::memcmp(words + 1, candidate + 1, sizeof(words) - sizeof(words[0]));
    const bool zero_tail = std::all_of(std::begin(words) + 1, std::end(words), [](UINT word) { return !word; });
    const auto recording_id = compute_output_recording(self);
    log("x2w-mesh86 material table key=%016llx frame=%ld recording=%lld list=%p stage=%s t%u root=%u offset=0x%x "
        "table_cpu=0x%llx table_gpu=0x%llx table_heap=0x%llx table_matches=%u table_bytes=%llu entry=0x%llx "
        "heap=0x%llx heap_cpu=0x%llx heap_slots=%u stride=%u words=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x "
        "stable=%u compact_shape=%u verdict=%s",
        key, InterlockedCompareExchange(&frame_number, 0, 0), recording_id, self, stage ? "pixel" : "mesh",
        binding.shader_register, binding.root_parameter, binding.byte_offset, table.address,
        table_matches == 1 ? table_gpu : 0, table_matches == 1 ? table_heap : 0, table_matches, table.bytes, entry,
        pass.source_view_heap, pass.title_view_heap.address, pass.mesh_heap_slots, pass.mesh_heap_increment,
        words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7],
        static_cast<unsigned>(table_stable), static_cast<unsigned>(logical && zero_tail), refusal);

    if (table_matches == 1 && table_desktop_entry) {
        ViewRecord shadow{};
        bool materialized = false;
        AcquireSRWLockShared(&note_lock);
        const auto* slot = shadow_slot(table_desktop_entry);
        const UINT id = slot ? *slot : 0;
        if (id && id <= view_records().size()) {
            shadow = view_records()[id - 1];
            materialized = view_materialized()[id - 1] != 0;
        }
        ReleaseSRWLockShared(&note_lock);
        log("x2w-mesh86 material publication key=%016llx recording=%lld entry=0x%llx shadow=%u slot=%u owner=0x%llx from_cpu=0x%llx materialized=%u",
            key, recording_id, entry, id, shadow.slot, shadow.resource, shadow.dest_title, static_cast<UINT>(materialized));
    }

    ViewRecord token{};
    bool created = false;
    const bool known = found && candidate[0] == view_token_magic && token_view(candidate, token, &created);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    if (known && token.slot == 18 && token.desc_bytes >= ViewRecord::srv_desc_bytes)
        std::memcpy(&srv, token.desc, ViewRecord::srv_desc_bytes);
    const auto& buffer = srv.Buffer;
    auto* owner = known ? as_wrapper(reinterpret_cast<const void*>(token.resource)) : nullptr;
    const auto raw_address = u64{candidate[0]} | (u64{candidate[1] & 0xffffu} << 32);
    const UINT raw_stride = (candidate[1] >> 16) & 0x3fffu;
    u64 bytes = 0, offset = 0;
    bool offset_known = false;
    if (srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const UINT element = buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW && srv.Format == DXGI_FORMAT_R32_TYPELESS &&
            !buffer.StructureByteStride ? 4 : buffer.Flags != D3D12_BUFFER_SRV_FLAG_NONE ? 0 :
            buffer.StructureByteStride ? buffer.StructureByteStride : x2w_startup::typed_buffer_format_bytes(srv.Format);
        offset_known = x2w_startup::buffer_srv_offset(token.desc, token.desc_bytes, srv, element, offset);
        bytes = u64{buffer.NumElements} * element;
    } else if (found && candidate[0] != view_token_magic && candidate[2]) {
        bytes = u64{raw_stride ? raw_stride : 1u} * candidate[2];
        const auto placed = placed_buffer_range(self->own().list_device, raw_address, bytes);
        if (!placed.reject && placed.owner) {
            owner = const_cast<Wrapper*>(placed.owner);
            offset = raw_address - reinterpret_cast<u64>(owner->own().title_memory);
            offset_known = true;
        }
    }
    const auto* info = owner && owner->own().kind == resource_kind ? resource_info(owner) : nullptr;
    const auto guest = info ? reinterpret_cast<u64>(owner->own().title_memory) : 0;
    const bool live = info && InterlockedCompareExchange(&owner->own().refs, 0, 0) > 0;
    const bool buffer_owner = info && info->console.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    const u64 width = buffer_owner ? info->console.Width : 0;
    auto* native = live && buffer_owner ? static_cast<ID3D12Resource*>(owner->own().real) : nullptr;
    const u64 gpu = native ? native->GetGPUVirtualAddress() : 0;
    const bool fits = offset_known && bytes && offset <= width && bytes <= width - offset;
    log("x2w-mesh86 material candidate key=%016llx recording=%lld logical=0x%x entry=0x%llx found=%u stable=%u match_suffix=%u "
        "words=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x token_known=%u token_slot=%u token_id=0x%x created=%u "
        "published_cpu=0x%llx published_desktop=0x%llx dimension=%u format=%u first=%llu elements=%u elem_stride=%u flags=%u "
        "owner=%p owner_live=%u placement=%u guest=0x%llx gpu=0x%llx owner_bytes=%llu offset=%llu bytes=%llu "
        "range_known=%u range_fits=%u minimum=%u",
        key, recording_id, logical, candidate_entry, static_cast<unsigned>(found), static_cast<unsigned>(candidate_stable),
        static_cast<unsigned>(exact_tail), candidate[0], candidate[1], candidate[2], candidate[3], candidate[4], candidate[5],
        candidate[6], candidate[7], static_cast<unsigned>(known), token.slot, token.id, static_cast<unsigned>(created),
        token.dest_title, token.dest_desktop, static_cast<unsigned>(srv.ViewDimension), static_cast<unsigned>(srv.Format),
        srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ? buffer.FirstElement : 0,
        srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ? buffer.NumElements : 0,
        srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ? buffer.StructureByteStride : raw_stride,
        srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ? static_cast<unsigned>(buffer.Flags) : 0,
        owner, static_cast<unsigned>(live), info ? static_cast<unsigned>(info->placement) : 0, guest, gpu, width,
        offset, bytes, static_cast<unsigned>(offset_known), static_cast<unsigned>(fits), binding.required_bytes);
}
} // namespace

const char* bind_native_mesh86(Wrapper* self, Pass& pass, ID3D12GraphicsCommandList* list, ID3D12Resource* arguments) try
{
    using Kind = x2w::ComputeViewKind;
    const auto& pipeline = pass.indirect_graphics;
    const auto& plan = *pipeline.native_mesh86;
    const auto no_index = UINT_MAX;
    auto* device = device_of(self->own().list_device);
    struct StageConstants { std::array<UINT, 32> words{}; UINT next = 0; };
    StageConstants constants[2];
    const NativeMesh86Bindings::Stage* stages[]{&plan.mesh, &plan.pixel};
    for (unsigned index = 0; index < 2; ++index) {
        for (const auto& block : stages[index]->constants) {
            const UINT mask = (1u << block.count) - 1;
            if ((pass.constant_words_bound[block.root_parameter] & mask) != mask)
                return "native Mesh86 root constants are incomplete";
            auto& dst = constants[index];
            std::copy_n(pass.constants[block.root_parameter], block.count, dst.words.data() + dst.next);
            dst.next += block.count;
        }
    }
    std::optional<x2w_startup::ExclusiveNoteLock> draw_guard(std::in_place, draw_lock);
    std::vector<Mesh86HeapEntry> descriptors(plan.view_count);
    std::vector<std::pair<ID3D12Resource*, bool>> buffer_states;
    std::unordered_map<ID3D12Resource*, DXGI_FORMAT> texture_states;
    std::vector<ID3D12Resource*> material_refresh;
    std::vector<std::pair<ID3D12Resource*, ID3D12Resource*>> attachment_copies;
    struct DwordTextureCopy { D3D12_TEXTURE_COPY_LOCATION destination, source; };
    std::vector<DwordTextureCopy> dword_texture_copies;
    pass.mesh_probe_inputs = {};
    const auto buffer = [&](UINT slot, IndirectBufferView view, bool typed = false,
                            const x2w::ComputeViewBinding* probe = nullptr) -> const char* {
        if (view.resource && view.resource == arguments) return "material buffer aliases the indirect argument buffer";
        if (view.source == IndirectBufferView::aligned_gpu_copy) {
            const auto copy = stage_aligned_buffer_view(self, view.resource, view.offset, view.bytes);
            if (!copy.resource) return "aligned material buffer copy could not be staged";
            view.resource = copy.resource;
            view.offset = copy.offset;
            view.upload = false;
        } else if (view.source == IndirectBufferView::address_srv_snapshot) {
            std::vector<unsigned char> data(static_cast<std::size_t>(view.bytes));
            if (!copy_title_bytes(data.data(), reinterpret_cast<const void*>(view.snapshot_address), data.size()))
                return "address-only material SRV snapshot source is unreadable";
            const auto slice = stage_mesh86_snapshot(self, view.snapshot_address, std::move(data));
            if (!slice.mapped)
                return "address-only material SRV snapshot could not be staged";
            view.offset = slice.offset;
            view.resource = slice.resource;
            static const bool trace = x2w_local::env_on("X2W_D3D12_TRACE_DIRECT_MESH");
            static LONG snapshots;
            if (trace && first_calls(snapshots, 32))
                log("x2w-mesh86 address SRV snapshot mesh86=%016llx slot=%u address=0x%llx bytes=%llu",
                    pass.pipeline->own().mesh86_key, slot, view.snapshot_address, view.bytes);
        } else if (!view.resource && (view.source == 2 || view.source == 3)) {
            const auto data = mesh86_upload(self, view.bytes);
            if (!data.resource) return "material buffer snapshot allocation failed";
            auto* to = reinterpret_cast<void*>(data.cpu);
            if (view.source == 3) std::memset(to, 0, static_cast<size_t>(view.bytes));
            else if (!copy_title_bytes(to, reinterpret_cast<const void*>(view.snapshot_address),
                                       static_cast<size_t>(view.bytes))) return "material buffer snapshot source is unreadable";
            view.resource = data.resource;
            view.offset = data.offset;
        }
        if (!view.resource) return "material buffer has no desktop resource";
        if (!view.bytes || view.bytes % 4 || view.bytes > (u64{4} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP))
            return "material buffer size is invalid for a desktop SRV";
        if (view.offset % (typed ? 4 : D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT))
            return "material buffer offset is unaligned for a desktop SRV";
        if (!retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(view.resource)))
            return "material buffer could not be retained with the recording";
        if (view.source == IndirectBufferView::placed_material_refresh)
            material_refresh.push_back(view.resource);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{typed ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_TYPELESS,
            D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        srv.Buffer = {view.offset / 4, static_cast<UINT>(view.bytes / 4), 0,
                      typed ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
        if (probe) {
            const auto capture = [&](UINT index, UINT offset) {
                if (offset >= view.bytes) return;
                pass.mesh_probe_inputs[index] = {view.resource, view.offset + offset,
                    view.snapshot_address ? view.snapshot_address + offset : 0, view.bytes,
                    static_cast<UINT>((std::min)(view.bytes - offset, u64{64})), view.source, view.upload};
            };
            if (probe->root_parameter == 1) {
                if (probe->byte_offset == 0x40) capture(0, 0);
                if (probe->byte_offset == 0x80) capture(1, 0);
                if (probe->byte_offset == 0xa0) capture(2, 352);
            } else if (probe->root_parameter == 3 && probe->kind == Kind::root_buffer_srv) {
                capture(3, 0);
                capture(4, 96);
            }
        }
        descriptors[slot] = {view.resource, srv};
        buffer_states.emplace_back(view.resource, view.upload);
        return nullptr;
    };
    // A buffer_load_format_x source, from a heap slot or a table: an R32_UINT view of 4-byte elements.
    // A raw V# must address elements linearly, and a table V# must also name a 32-bit data format (see
    // mesh86_typed_vsharp.h), so the R32_UINT view returns the same dword the guest format load would.
    const auto typed_dword = [&](UINT slot, const UINT (&words)[8], bool table = false) -> const char* {
        Mesh86Texture typed;
        if (words[0] == view_token_magic &&
            (!mesh86_texture(words, typed) || typed.view.ViewDimension != D3D12_SRV_DIMENSION_BUFFER ||
             typed.view.Format != DXGI_FORMAT_R32_UINT || typed.view.Buffer.Flags || typed.view.Buffer.StructureByteStride))
            return "native Mesh86 typed buffer slot is not R32_UINT";
        if (words[0] != view_token_magic && !x2w_startup::mesh86_typed_identity_map(words[3]))
            return "native Mesh86 typed buffer descriptor uses another component map";
        if (words[0] != view_token_magic && !x2w_startup::mesh86_typed_linear(words[1], words[3]))
            return "native Mesh86 typed buffer descriptor is swizzled or adds the thread ID";
        if (table && words[0] != view_token_magic && !x2w_startup::mesh86_typed_dword_format(words[3]))
            return "native Mesh86 typed buffer descriptor is not a 32-bit format";
        const auto view = indirect_table_buffer(self, words, false, nullptr, 16u << 20, 4, true);
        if (view.stride != 4) return "native Mesh86 typed buffer view has the wrong stride";
        return buffer(slot, view, true);
    };
    const auto image = [&](Mesh86Texture& texture, bool heap_candidate = false, bool priority = false) -> const char* {
        bool already_ready = false;
        UINT64 backing_limit = UINT64_MAX;
        if (heap_candidate && texture.owner) {
            auto* resident = sampled_address_texture(texture.owner, false);
            already_ready = mesh86_texture_ready(self, texture.owner, resident, list);
            if (!already_ready)
                if (const char* reason = mesh86_stage_heap_texture(device, texture.owner, resident, backing_limit, priority))
                    return reason;
        }
        if (const char* reason = mesh86_realize_texture(self, texture, backing_limit)) return reason;
        const bool depth = writable_depth_view(pass, texture.resource, texture.view.Format);
        const bool color = texture.resource && std::find(pass.bound_targets, pass.bound_targets + pass.target_count,
            texture.resource) != pass.bound_targets + pass.target_count;
        if (depth || color) {
            auto* source = texture.resource;
            auto& copy = pass.mesh86_attachment_copies[source];
            if (!copy) {
                const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
                const auto desc = source->GetDesc();
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&copy))))
                    return "Mesh86 could not allocate an attachment copy";
                if (!retain_with_recording(self, copy)) {
                    copy.Reset();
                    return "Mesh86 could not retain an attachment copy";
                }
            }
            if (texture_states.try_emplace(copy.Get(), texture.view.Format).second) attachment_copies.emplace_back(source, copy.Get());
            texture.resource = copy.Get();
            return nullptr;
        }
        if (!texture.resource) return nullptr;
        if (const auto known = texture_states.find(texture.resource); known != texture_states.end()) {
            if (texture.resource == pass.bound_depth &&
                depth_states::sampled_plane(known->second) != depth_states::sampled_plane(texture.view.Format))
                known->second = DXGI_FORMAT_UNKNOWN;
            return nullptr;
        }
        if (!retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(texture.resource)))
            return "texture backing could not be retained";
        if (!already_ready && !texture.rgb9e5_alias) {
            if (!upload_texture(self, texture.owner, texture.resource)) return "texture upload failed";
            if (heap_candidate && !mesh86_texture_ready(self, texture.owner, texture.resource, list))
                return "heap texture upload has not completed recording";
        }
        texture_states.try_emplace(texture.resource, texture.view.Format);
        return nullptr;
    };
    const auto dword_texture = [&](UINT slot, Mesh86Texture& texture) -> const char* {
        if (const char* reason = image(texture)) return reason;
        if (!texture.resource) return buffer(slot, {nullptr, 0, 16, 0, true, 3}, true);
        const auto source_desc = texture.resource->GetDesc();
        const UINT mip = texture.view.Texture1D.MostDetailedMip;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT rows = 0;
        UINT64 row_bytes = 0, total = 0;
        device->GetCopyableFootprints(&source_desc, mip, 1, 0, &footprint, &rows, &row_bytes, &total);
        if (rows != 1 || !total || !row_bytes || row_bytes % sizeof(UINT) || row_bytes > total ||
            footprint.Footprint.Format != DXGI_FORMAT_R32_UINT)
            return "Texture1D has no exact R32_UINT copy footprint";
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const auto desc = x2w_startup::linear_detail::buffer(total, D3D12_RESOURCE_FLAG_NONE);
        x2w_startup::ComPtr<ID3D12Resource> scratch;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_PPV_ARGS(&scratch))))
            return "Texture1D dword view allocation failed";
        if (const char* reason = buffer(slot, {scratch.Get(), 0, row_bytes}, true)) return reason;
        DwordTextureCopy copy{{scratch.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
                             {texture.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}};
        copy.destination.PlacedFootprint = footprint;
        copy.source.SubresourceIndex = mip;
        dword_texture_copies.push_back(copy);
        return nullptr;
    };
    const u64 mesh_key = pass.pipeline->own().mesh86_key;
    for (unsigned index = 0; index < 2; ++index) {
        const auto& stage = *stages[index];
        std::vector<UINT> strides(stage.views.size());
        for (const auto& source : stage.views) {
            const UINT slot = stage.table_start + source.shader_register;
            const bool float_load = source.kind == Kind::float_2d_load_srv;
            const bool d16_load = source.kind == Kind::d16_load_srv;
            if (source.kind == Kind::texture_srv || source.kind == Kind::comparison_texture_srv || float_load || d16_load) {
                UINT words[8];
                if (!read_title_view_record(pass.view_tables[source.root_parameter], source.byte_offset, words))
                    return "native Mesh86 material texture descriptor is outside its table";
                Mesh86Texture texture;
                const auto dim = mesh86_srv_dimension(source.image_dimension);
                const char* reason = nullptr;
                if (d16_load) {
                    reason = mesh86_table_texture(words, dim, false, texture, true);
                    if (!reason && texture.owner) reason = image(texture);
                } else if (std::all_of(std::begin(words), std::end(words), [](UINT word) { return !word; })) {
                    texture.view = mesh86_null_texture(dim, source.kind == Kind::comparison_texture_srv);
                } else if (!mesh86_table_texture(pass, words, texture)) {
                    reason = "material texture record does not resolve to a table or heap SRV";
                } else if (texture.view.ViewDimension != dim) {
                    reason = "material texture view dimension differs from the shader";
                } else if (!texture.owner) {
                    texture.view = mesh86_null_texture(dim, source.kind == Kind::comparison_texture_srv);
                } else if (float_load && x2w::dxil_io_component(texture.view.Format) != 9) {
                    reason = "fixed Texture2D load requires a float or normalized SRV";
                } else {
                    reason = image(texture);
                }
                if (reason) {
                    trace_mesh86_view_refusal(mesh_key, index, source.shader_register, source.root_parameter,
                                             source.byte_offset, dim, words, texture, reason);
                    return reason;
                }
                descriptors[slot] = {texture.resource, texture.view};
            } else if (source.kind == Kind::typed_buffer_srv) {
                UINT words[8];
                if (!read_title_view_record(pass.view_tables[source.root_parameter], source.byte_offset, words))
                    return "native Mesh86 typed buffer descriptor is outside its table";
                UINT descriptor[8]{};
                const auto* input = mesh86_table_buffer_record(pass, words, descriptor);
                if (!input) return "material heap slot does not contain a typed buffer descriptor";
                if (input == descriptor) std::copy_n(descriptor, std::size(descriptor), words);
                if (const char* reason = typed_dword(slot, words, true)) return reason;
                strides[source.shader_register] = 4;
            } else {
                const char* reason = nullptr;
                UINT words[8]{};
                const auto view = mesh86_material_buffer(self, pass, source, reason, words);
                if (!reason && source.kind == Kind::indexed_raw_srv) {
                    if (view.stride != source.required_bytes)
                        reason = "indexed raw SRV record stride mismatch";
                    else if (view.bytes > UINT_MAX || view.bytes % source.required_bytes)
                        reason = "indexed raw SRV size is invalid for its record stride";
                }
                if (!reason) reason = mesh86_material_range_refusal(view, source,
                    (*pass.root)[source.root_parameter].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE);
                if (!reason) reason = buffer(slot, view, false,
                    plan.export_probe_parameter != no_index && !index ? &source : nullptr);
                if (!reason && view.source == 3) {
                    // An empty guest view (no records) reads zeros on the hardware. Keep the
                    // descriptor identity in the log so the table and record can be traced.
                    using Empty = std::tuple<u64, unsigned, UINT>;
                    static std::vector<Empty> reported;
                    const Empty id{mesh_key, index, source.shader_register};
                    if (reported.size() < 64 && std::find(reported.begin(), reported.end(), id) == reported.end()) {
                        reported.push_back(id);
                        const auto& table = pass.view_tables[source.root_parameter];
                        log("x2w-mesh86 empty input buffer list=%p mesh86=%016llx stage=%s srv=t%u root=%u table_offset=0x%x "
                            "table=0x%llx table_bytes=%llu descriptor=%08x,%08x,%08x,%08x -> %llu zero bytes",
                            self, mesh_key, index ? "pixel" : "mesh", source.shader_register, source.root_parameter,
                            source.byte_offset, table.address, table.bytes, words[0], words[1], words[2], words[3],
                            view.bytes);
                    }
                }
                static const bool trace_material = x2w_local::env_on("X2W_D3D12_TRACE_DIRECT_MESH");
                if (!reason && !index && source.shader_register == 3 && trace_material) {
                    static const auto selected = probe_key("X2W_D3D12_MESH_VIEW_KEY");
                    static LONG samples;
                    if (selected == mesh_key && first_calls(samples, 4)) {
                        log("x2w-mesh86 material bound key=%016llx frame=%ld recording=%lld resource=%p offset=%llu bytes=%llu stride=%u source=%d",
                            mesh_key, InterlockedCompareExchange(&frame_number, 0, 0), compute_output_recording(self),
                            view.resource, view.offset, view.bytes, view.stride, view.source);
                        trace_mesh86_material_table(self, pass, mesh_key, index, source, words, "bound");
                    }
                }
                if (reason) {
                    if (trace_material) {
                        // This is the first failure of this binding attempt. Report its shape once under draw_lock.
                        using Failure = std::tuple<u64, unsigned, UINT, UINT, UINT, const char*>;
                        static std::vector<Failure> reported;
                        const u64 key = pass.pipeline->own().mesh86_key;
                        const Failure id{key, index, source.shader_register, source.root_parameter, source.byte_offset, reason};
                        if (reported.size() < 64 && std::find(reported.begin(), reported.end(), id) == reported.end()) {
                            reported.push_back(id);
                            ViewRecord token{};
                            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                            if (words[0] == view_token_magic && token_view(words, token) && token.slot == 18 &&
                                token.desc_bytes >= sizeof(srv))
                                std::memcpy(&srv, token.desc, sizeof(srv));
                            const D3D12_BUFFER_SRV window = srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER
                                ? srv.Buffer : D3D12_BUFFER_SRV{};
                            log("x2w-mesh86 material refused list=%p mesh86=%016llx stage=%s srv=t%u root=%u table_offset=0x%x "
                                "root_type=%u needed=%u size=%llu stride=%u descriptor=%08x,%08x,%08x,%08x "
                                "format=%u first=%llu elements=%u element_stride=%u flags=%u reason=%s",
                                self, key, index ? "pixel" : "mesh", source.shader_register, source.root_parameter, source.byte_offset,
                                static_cast<UINT>((*pass.root)[source.root_parameter].type), source.required_bytes, view.bytes,
                                view.stride, words[0], words[1], words[2], words[3], static_cast<UINT>(srv.Format),
                                window.FirstElement, window.NumElements, window.StructureByteStride,
                                static_cast<UINT>(window.Flags), reason);
                            trace_mesh86_material_table(self, pass, key, index, source, words, reason);
                        }
                    }
                    return reason;
                }
                strides[source.shader_register] = view.stride;
            }
        }
        for (unsigned srv : stage.strides) {
            if (srv >= strides.size() || !strides[srv]) return "native Mesh86 material buffer stride is missing";
            auto& dst = constants[index];
            dst.words[dst.next++] = strides[srv];
        }
    }
    for (const auto& selector : plan.mesh_heap) {
        const UINT word = pass.constants[selector.root_parameter][selector.dword];
        const UINT slot = ((word >> selector.shift) & selector.mask) + selector.base;
        UINT words[8];
        if (!read_title_heap_record(pass, slot, words))
            return "native Mesh86 typed buffer slot is outside the bound heap";
        if (words[0] != view_token_magic && !x2w_startup::mesh86_typed_linear(words[1], words[3]))
            return "native Mesh86 typed buffer descriptor is swizzled or adds the thread ID";
        Mesh86Texture typed;
        const char* reason = nullptr;
        const auto view = mesh86_heap_dword(self, words, typed, reason);
        if (!reason) reason = buffer(slot, view, true);
        else if (typed.view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D && typed.view.Format == DXGI_FORMAT_R32_UINT &&
                 typed.view.Shader4ComponentMapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
            reason = dword_texture(slot, typed);
        if (reason) {
            trace_mesh86_view_refusal(mesh_key, 2, slot, selector.root_parameter, slot * pass.mesh_heap_increment,
                                     D3D12_SRV_DIMENSION_BUFFER, words, typed, reason);
            return reason;
        }
    }
    const auto add_image = [&](Mesh86Texture& texture) {
        if (descriptors.size() >= D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1) return no_index;
        const auto slot = static_cast<UINT>(descriptors.size());
        descriptors.push_back({texture.resource, texture.view});
        return slot;
    };
    const bool mesh_sample_map = plan.mesh_sample_map_slot != no_index;
    if (plan.mesh.map_slot != no_index || plan.pixel.map_slot != no_index || mesh_sample_map) {
        if (!pass.mesh_heap_slots || pass.mesh_heap_slots > x2w::raw_heap_slot_count)
            return "native Mesh86 requires a bounded logical heap";
        using Record1D = x2w_startup::SparseMeshTextureSlotMap::Record;
        using Record2D = x2w_startup::SparsePixelTextureSlotMap::Record;
        const bool mesh_map = plan.mesh.map_slot != no_index, pixel_map = plan.pixel.map_slot != no_index;
        UINT pixel_last = 0;
        for (const auto& span : plan.pixel_heap)
            pixel_last = (std::max)(pixel_last, (std::min)(span.last, pass.mesh_heap_slots - 1));
        const UINT slots = mesh_map || mesh_sample_map ? pass.mesh_heap_slots : pixel_last + 1;
        std::array<UINT, 3> nulls{};
        constexpr D3D12_SRV_DIMENSION dims[]{D3D12_SRV_DIMENSION_TEXTURE1D, D3D12_SRV_DIMENSION_TEXTURE2D,
                                            D3D12_SRV_DIMENSION_TEXTURE2DARRAY};
        for (UINT kind = 0; kind < 3; ++kind) {
            Mesh86Texture texture{nullptr, nullptr, mesh86_null_texture(dims[kind])};
            nulls[kind] = add_image(texture);
            if (nulls[kind] == no_index) return "native Mesh86 physical descriptor heap is full";
        }
        std::optional<x2w_startup::SparseMeshTextureSlotMap> mesh_records;
        if (mesh_map) mesh_records.emplace(Record1D{nulls[0], 0, 0, 0});
        std::optional<x2w_startup::SparsePixelTextureSlotMap> pixel_records;
        if (pixel_map || mesh_sample_map) pixel_records.emplace(Record2D{nulls[1], nulls[2]});
        const auto wanted_at = [&](UINT slot) {
            unsigned wanted = unsigned(mesh_map) | (unsigned(mesh_sample_map) << 1);
            if (pixel_map)
                for (const auto& span : plan.pixel_heap)
                    if (slot >= span.first && slot <= span.last) wanted |= span.dimension == 1 ? 2 : 4;
            return wanted;
        };
        static const auto trace_slots = probe_keys("X2W_D3D12_TRACE_MESH_VIEW_SLOTS");
        static const auto trace_mesh = probe_key("X2W_D3D12_MESH_VIEW_KEY");
        const bool trace_projection = trace_slots.front() && trace_mesh == mesh_key;
        std::array<bool, std::tuple_size_v<ProbeKeys>> visited{};
        const auto trace_view = [&](UINT slot, unsigned wanted, const UINT* words, const Mesh86Texture& texture,
                                    const char* status, UINT physical = UINT_MAX) {
            const auto it = std::find(trace_slots.begin(), trace_slots.end(), slot);
            if (!slot || it == trace_slots.end()) return;
            const auto index = it - trace_slots.begin();
            visited[index] = true;
            static std::array<LONG, std::tuple_size_v<ProbeKeys>> samples{};
            if (!first_calls(samples[index], 12)) return;
            const UINT empty[8]{};
            if (!words) words = empty;
            log("x2w-mesh86 logical view mesh86=%016llx frame=%ld slot=0x%x wanted=0x%x "
                "words=%08x,%08x,%08x,%08x,%08x,%08x dim=%u format=%u owner=%p texture=%p physical=%u status=%s",
                mesh_key, InterlockedCompareExchange(&frame_number, 0, 0), slot, wanted,
                words[0], words[1], words[2], words[3], words[4], words[5], static_cast<UINT>(texture.view.ViewDimension),
                static_cast<UINT>(texture.view.Format), texture.owner, texture.resource, physical, status);
        };
        const auto project = [&](UINT slot, unsigned wanted, const UINT* words, bool stage_only = false) -> const char* {
            Mesh86Texture texture;
            if (!mesh86_texture(words, texture)) {
                if (trace_projection) trace_view(slot, wanted, words, texture, "no desktop view");
                const auto type = words[3] >> 28;
                const unsigned raw_kind = type == 8 ? 1 : type == 9 ? 2 : type == 13 ? 4 : 0;
                if ((wanted & raw_kind) && (words[0] || (words[1] & 255)))
                    trace_mesh86_view_refusal(mesh_key, 2, slot, UINT_MAX, slot * pass.mesh_heap_increment,
                        dims[raw_kind == 1 ? 0 : raw_kind == 2 ? 1 : 2], words, texture,
                        "logical heap image has no desktop view yet");
                return nullptr;
            }
            const auto dim = texture.view.ViewDimension;
            const unsigned column = dim == dims[0] ? 0 : dim == dims[1] ? 1 : dim == dims[2] ? 2 : 3;
            if (column == 3 || !(wanted & (1u << column)) || !texture.owner) {
                if (trace_projection)
                    trace_view(slot, wanted, words, texture, texture.owner ? "view dimension outside the plan" : "no resource owner");
                return nullptr;
            }
            const auto format = texture.view.Format;
            const bool compressed_float = (format >= DXGI_FORMAT_BC1_UNORM && format <= DXGI_FORMAT_BC5_SNORM &&
                                           !x2w_startup::is_typeless(format)) ||
                format == DXGI_FORMAT_BC6H_UF16 || format == DXGI_FORMAT_BC6H_SF16 ||
                format == DXGI_FORMAT_BC7_UNORM || format == DXGI_FORMAT_BC7_UNORM_SRGB;
            if ((column == 0 && plan.mesh_texture_heap_d16 &&
                 x2w_startup::d16_srv_mode(format) != x2w_startup::D16SrvMode::float_exact) ||
                (column == 1 && mesh_sample_map &&
                 !float_uav_format(format) && !srgb_uav_format(format) && !compressed_float)) {
                if (trace_projection) trace_view(slot, wanted, words, texture, "view format outside the plan");
                trace_mesh86_view_refusal(mesh_key, 2, slot, UINT_MAX, slot * pass.mesh_heap_increment,
                                          dim, words, texture, "Mesh86 D16 requires a float or normalized texture view");
                return nullptr;
            }
            if (const char* reason = image(texture, true, stage_only)) {
                if (stage_only) return reason;
                if (trace_projection) trace_view(slot, wanted, words, texture, reason);
                // Like the VIC descriptor heap, keep a dimension-correct null
                // for an unavailable candidate in a dynamically indexed range.
                // Explicit texture bindings are checked separately above.
                trace_mesh86_view_refusal(mesh_key, 2, slot, UINT_MAX, slot * pass.mesh_heap_increment,
                                            dim, words, texture, reason);
                return nullptr;
            }
            if (stage_only) return nullptr;
            const auto physical = add_image(texture);
            if (physical == no_index) return "native Mesh86 physical descriptor heap is full";
            if (trace_projection) trace_view(slot, wanted, words, texture, "projected", physical);
            if (column == 0) {
                const auto metadata = mesh86_image_words(texture);
                mesh_records->append(slot, {physical, metadata[0], metadata[1], metadata[2]});
            } else {
                Record2D record{nulls[1], nulls[2]};
                record[column - 1] = physical;
                pixel_records->append(slot, record);
                if (column == 1 && mesh_sample_map && mesh_records) {
                    const auto metadata = mesh86_image_words(texture);
                    mesh_records->append(slot, {nulls[0], metadata[0], metadata[1], metadata[2]});
                }
            }
            return nullptr;
        };

        // Feedback from the previous completed draw only chooses which uploads
        // to attempt first. Revalidate every token from this recording's heap.
        if (mesh_material_feedback_enabled()) {
            MeshMaterialDemand demand;
            {
                const std::lock_guard lock(mesh_material_demand_mutex);
                demand = mesh_material_demand;
            }
            if (demand.key == mesh_key) {
                for (std::size_t index = 0; index < demand.slots.size(); ++index) {
                    const UINT slot = demand.slots[index];
                    if (slot >= slots || std::find(demand.slots.begin(), demand.slots.begin() + index, slot) !=
                        demand.slots.begin() + index) continue;
                    const unsigned wanted = wanted_at(slot) & (index == 2 ? 4u : 2u);
                    UINT words[8]{};
                    if (!wanted || !read_title_heap_record(pass, slot, words)) continue;
                    const auto reason = project(slot, wanted, words, true);
                    static LONG samples;
                    if (first_calls(samples, 16))
                        log("x2w-mesh86 material priority mesh86=%016llx slot=0x%x status=%s",
                            mesh_key, slot, reason ? reason : "considered");
                }
            }
        }

        using Cache = x2w_startup::ComputeRawHeapCache;
        using x2w_startup::RawHeapDiagnostic;
        const auto diagnostic = x2w_startup::raw_heap_diagnostic();
        LARGE_INTEGER start{}, end{};
        if (diagnostic != RawHeapDiagnostic::none) QueryPerformanceCounter(&start);
        Cache::Snapshot snapshot;
        x2w_startup::RawHeapSyncStats stats;
        bool synced = false, watched = false;
        // Both stages can use this view heap. Share the descriptor snapshot
        // with compute, including its one write-watch cursor, and resolve
        // resources afresh. A bounded PS-only span keeps its narrower walk.
        if ((mesh_map || mesh_sample_map) && diagnostic != RawHeapDiagnostic::full) {
            const auto base = pass.title_view_heap.record(0, UINT64{slots} * pass.mesh_heap_increment);
            if (const auto cache = pass.compute_raw_heap_cache.lock(); cache && cache->matches(base, slots, pass.mesh_heap_increment)) {
                try {
                    synced = cache->sync(snapshot, stats, watched);
                } catch (const std::bad_alloc&) {
                    // The per-slot walk can work without a descriptor snapshot.
                }
            }
        }
        if (synced) {
            for (const auto& chunk : snapshot)
                for (const auto& record : *chunk)
                    if (record.kinds & Cache::image)
                        if (const char* reason = project(record.slot, wanted_at(record.slot), record.words.data())) return reason;
        } else {
            stats = {};
            for (UINT slot = 0; slot < slots; ++slot) {
                const unsigned wanted = wanted_at(slot);
                if (!wanted) continue;
                UINT words[8];
                if (!read_title_heap_record(pass, slot, words))
                    return "native Mesh86 logical heap record is unreadable";
                ++stats.scanned_slots;
                if (const char* reason = project(slot, wanted, words)) return reason;
            }
        }
        if (trace_projection) {
            for (std::size_t index = 0; index < trace_slots.size() && trace_slots[index]; ++index) {
                if (visited[index] || trace_slots[index] >= slots) continue;
                const auto slot = static_cast<UINT>(trace_slots[index]);
                UINT words[8]{};
                const bool read = read_title_heap_record(pass, slot, words);
                trace_view(slot, wanted_at(slot), words, {}, read ? "not selected by the projection" : "unreadable");
            }
        }
        if (diagnostic != RawHeapDiagnostic::none) {
            LARGE_INTEGER frequency{};
            QueryPerformanceCounter(&end);
            QueryPerformanceFrequency(&frequency);
            log("x2w-mesh86 heap sync: %s scanned=%u compared=%llu project-ns=%llu",
                synced ? (watched ? "write-watch" : "compare") : "full", stats.scanned_slots, stats.compared_bytes,
                (end.QuadPart - start.QuadPart) * 1000000000ull / frequency.QuadPart);
        }
        const UINT64 mesh_bytes = mesh_records ? mesh_records->bytes() : 0;
        const UINT64 pixel_bytes = pixel_records ? pixel_records->bytes() : 0;
        const UINT64 pixel_paged_bytes = pixel_records ? sizeof(UINT) * (x2w::raw_heap_directory_words +
            (UINT64{pixel_records->populated_pages()} + 1) * (1u << x2w::raw_heap_page_shift) * Record2D{}.size()) : 0;
        bool mesh_reused = false, pixel_reused = false;
        const auto mesh = mesh_records ? mesh86_immutable_map(self, device, *mesh_records, [](auto* dst, const auto& map) {
            std::memcpy(dst, map.data(), map.bytes());
        }, mesh_reused) : Mesh86SlotMapUpload{};
        const auto pixel = pixel_records ? mesh86_immutable_map(self, device, *pixel_records, [](auto* dst, const auto& map) {
            std::memcpy(dst, map.data(), map.bytes());
        }, pixel_reused) : Mesh86SlotMapUpload{};
        if ((mesh_map && !mesh.resource) || ((pixel_map || mesh_sample_map) && !pixel.resource))
            return "native Mesh86 cannot allocate slot maps";
        static UINT64 map_draws, mesh_saved, pixel_saved, mesh_written, pixel_written;
        (mesh_reused ? mesh_saved : mesh_written) += mesh_bytes;
        (pixel_reused ? pixel_saved : pixel_written) += pixel_bytes;
        if (++map_draws <= 8 || !(map_draws % 256))
            log("x2w-mesh86 slot map bytes mesh86=%016llx mesh=%llu/%llu pixel=%llu/%llu draws=%llu "
                "meshWritten=%llu pixelWritten=%llu meshReused=%llu pixelReused=%llu pixelPagedBytes=%llu", mesh_key, mesh_bytes,
                mesh_map ? UINT64{slots + 1} * sizeof(Record1D) : 0, pixel_bytes,
                pixel_records ? UINT64{(mesh_sample_map ? slots - 1 : pixel_last) + 2} * sizeof(Record2D) : 0, map_draws,
                mesh_written, pixel_written, mesh_saved, pixel_saved, pixel_paged_bytes);
        if (mesh_map)
            if (const char* reason = buffer(plan.mesh.map_slot, {mesh.resource.Get(), mesh.offset, mesh_bytes, 0, true}))
                return reason;
        if (pixel_map)
            if (const char* reason = buffer(plan.pixel.map_slot, {pixel.resource.Get(), pixel.offset, pixel_bytes, 0, true}))
                return reason;
        if (mesh_sample_map)
            if (const char* reason = buffer(plan.mesh_sample_map_slot, {pixel.resource.Get(), pixel.offset, pixel_bytes, 0, true}))
                return reason;
    }
    std::vector<std::pair<UINT, UINT64>> metadata;
    for (const auto& table : plan.pixel_words) {
        const auto data = mesh86_upload(self, table.bytes);
        if (!data.resource) return "native Mesh86 could not allocate numeric descriptor table";
        auto* bytes = reinterpret_cast<unsigned char*>(data.cpu);
        std::memset(bytes, 0, table.bytes);
        for (const auto offset : table.records) {
            UINT words[8];
            if (!read_title_view_record(pass.view_tables[table.guest], offset, words))
                return "native Mesh86 numeric descriptor is outside its table";
            if (words[0] == view_token_magic) {
                Mesh86Texture texture;
                if (!mesh86_texture(words, texture) || !image(texture)) return "native Mesh86 numeric image descriptor is invalid";
                const auto projected = mesh86_image_words(texture);
                std::memcpy(bytes + offset + 4, projected.data(), sizeof(projected));
            } else {
                std::memcpy(bytes + offset, words, sizeof(words));
            }
        }
        metadata.emplace_back(table.parameter, data.gpu);
    }
    const bool sampler = plan.sampler_parameter != no_index;
    if (sampler && !prepare_draw_sampler_heap(self, pass, list, true)) return "native Mesh86 sampler heap is unavailable";
    // For a selected color probe, sample the actual pixel SRV and its packed
    // texture map when a guest root word gives the material record byte offset.
    struct MaterialProbe { UINT root = UINT_MAX, word = 0, srv = 0; };
    static const auto material_probe = [] {
        char value[48]{};
        const DWORD length = GetEnvironmentVariableA("X2W_D3D12_MESH_MATERIAL_PROBE", value, sizeof(value));
        MaterialProbe probe;
        int consumed = 0;
        if (!length || length >= sizeof(value) ||
            std::sscanf(value, "%u,%u,%u%n", &probe.root, &probe.word, &probe.srv, &consumed) != 3 ||
            value[consumed] || probe.root >= 16 || probe.word >= 32) return MaterialProbe{};
        return probe;
    }();
    Mesh86HeapEntry material_view{}, material_slot_map{};
    if (material_probe.root != no_index && probe_selects(mesh_color_keys(), mesh_key) &&
        material_probe.srv < plan.pixel.views.size() &&
        (pass.constant_words_bound[material_probe.root] & (1u << material_probe.word))) {
        material_view = descriptors[plan.pixel.table_start + material_probe.srv];
        if (plan.pixel.map_slot < descriptors.size())
            material_slot_map = descriptors[plan.pixel.map_slot];
    }
    const auto physical_view_count = descriptors.size();
    DrawSamplerHeap views, previous_cpu_views, cpu_views;
    std::vector<bool> unchanged(descriptors.size(), false);
    DesktopAllocator* reused_recording = nullptr;
    if (!descriptors.empty()) {
        x2w_startup::ExclusiveNoteLock keep(allocator_lock);
        const auto recorded = list_recordings.find(self);
        if (recorded == list_recordings.end() || !recorded->second)
            return "native Mesh86 list has no recording";
        auto& allocator = *recorded->second;
        if (!allocator.mesh86_texture_pages.empty()) {
            const auto& previous = allocator.mesh86_texture_pages.back();
            const auto& entries = allocator.native_mesh86_entries;
            if (previous.first && previous.second.Get() == pipeline.texture_map_root.Get() &&
                std::equal(descriptors.begin(), descriptors.end(), entries.begin(), entries.end(),
                           [](const auto& a, const auto& b) { return a.same_descriptor(b); })) {
                views = previous.first;
                reused_recording = &allocator;
            } else if (allocator.native_mesh86_cpu_views) {
                previous_cpu_views = allocator.native_mesh86_cpu_views;
                const auto common = (std::min)(descriptors.size(), entries.size());
                for (std::size_t i = 0; i < common; ++i)
                    unchanged[i] = descriptors[i].same_descriptor(entries[i]);
            }
        }
    }
    if (!descriptors.empty() && !reused_recording) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            static_cast<UINT>(descriptors.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        // The descriptors are private to this draw and their resources are
        // retained by the recording. A driver allocation here must not hold up
        // binding or submitting other command lists behind draw_lock.
        draw_guard.reset();
        static const bool trace_heaps = x2w_local::env_on("X2W_D3D12_TRACE_DIRECT_MESH");
        LARGE_INTEGER heap_start{}, heap_end{};
        if (trace_heaps) QueryPerformanceCounter(&heap_start);
        if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&views)))) return "native Mesh86 view heap allocation failed";
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&cpu_views)))) cpu_views.Reset();
        const auto previous_cpu = previous_cpu_views ? previous_cpu_views->GetCPUDescriptorHandleForHeapStart()
                                                     : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const auto shader_visible = views->GetCPUDescriptorHandleForHeapStart();
        const auto cpu = cpu_views ? cpu_views->GetCPUDescriptorHandleForHeapStart() : shader_visible;
        const UINT step = device->GetDescriptorHandleIncrementSize(desc.Type);
        const auto at = [step](D3D12_CPU_DESCRIPTOR_HANDLE base, std::size_t index) {
            return D3D12_CPU_DESCRIPTOR_HANDLE{base.ptr + index * step};
        };
        const auto valid = [&](std::size_t index) { return descriptors[index].view.ViewDimension != D3D12_SRV_DIMENSION_UNKNOWN; };
        UINT copied = 0;
        for (std::size_t i = 0; i < descriptors.size();) {
            if (!valid(i)) { ++i; continue; }
            const auto first = i;
            do {
                const auto first_view = i;
                if (cpu_views && unchanged[i]) {
                    do { ++i; } while (i < descriptors.size() && valid(i) && unchanged[i]);
                    const auto count = static_cast<UINT>(i - first_view);
                    device->CopyDescriptorsSimple(count, at(cpu, first_view), at(previous_cpu, first_view), desc.Type);
                    copied += count;
                } else {
                    const auto& entry = descriptors[i];
                    device->CreateShaderResourceView(entry.resource, &entry.view, at(cpu, i));
                    ++i;
                }
            } while (i < descriptors.size() && valid(i));
            if (cpu_views)
                device->CopyDescriptorsSimple(static_cast<UINT>(i - first), at(shader_visible, first), at(cpu, first), desc.Type);
        }
        if (trace_heaps) {
            QueryPerformanceCounter(&heap_end);
            LARGE_INTEGER frequency{};
            QueryPerformanceFrequency(&frequency);
            const double ms = (heap_end.QuadPart - heap_start.QuadPart) * 1000.0 / frequency.QuadPart;
            static LONG samples, slow_samples;
            if (first_calls(samples, 8) || (ms >= 20.0 && first_calls(slow_samples, 32)))
                log("x2w-mesh86 descriptor heap mesh86=%016llx thread=%lu views=%u create_fill_ms=%.3f copied_srvs=%u",
                    mesh_key, GetCurrentThreadId(), desc.NumDescriptors, ms, copied);
        }
        draw_guard.emplace(draw_lock);
    }
    {
        x2w_startup::ExclusiveNoteLock keep(allocator_lock);
        const auto recorded = list_recordings.find(self);
        if (!self->own().list_open || self->own().real != list || recorded == list_recordings.end() || !recorded->second)
            return "native Mesh86 list has no recording";
        auto& allocator = *recorded->second;
        if (reused_recording && reused_recording != &allocator)
            return "native Mesh86 recording changed while binding";
        if (!reused_recording) {
            allocator.mesh86_texture_pages.emplace_back(views, pipeline.texture_map_root);
            allocator.native_mesh86_entries = std::move(descriptors);
            allocator.native_mesh86_cpu_views = std::move(cpu_views);
        }
    }
    if (reused_recording && x2w_local::env_on("X2W_D3D12_TRACE_DIRECT_MESH")) {
        static LONG samples;
        if (first_calls(samples, 16))
            log("x2w-mesh86 reused immutable descriptor heap mesh86=%016llx views=%zu", mesh_key, physical_view_count);
    }
    for (const auto& [source, destination] : attachment_copies) {
        require_state(self, source, D3D12_RESOURCE_STATE_COPY_SOURCE);
        require_state(self, destination, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(destination, source);
        if (source == pass.bound_depth)
            require_depth_attachment(self, source, pass.dsv_format, pass.depth_planes_writable);
        else
            require_state(self, source, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    for (const auto& copy : dword_texture_copies) {
        require_state(self, copy.source.pResource, D3D12_RESOURCE_STATE_COPY_SOURCE);
        require_state(self, copy.destination.pResource, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyTextureRegion(&copy.destination, 0, 0, 0, &copy.source, nullptr);
    }
    for (const auto& entry : buffer_states)
        if (!entry.second) require_state(self, entry.first, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    for (const auto& [resource, format] : texture_states)
        require_sampled_graphics_texture(self, resource, format,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[2]{};
    UINT heap_count = 0;
    if (views) heaps[heap_count++] = views.Get();
    if (sampler) heaps[heap_count++] = pass.sampler_heap.Get();
    if (heap_count) list->SetDescriptorHeaps(heap_count, heaps);
    list->SetGraphicsRootSignature(pipeline.texture_map_root.Get());
    for (unsigned index = 0; index < 2; ++index) {
        const auto& stage = *stages[index];
        if (stage.constants_parameter != no_index)
            list->SetGraphicsRoot32BitConstants(stage.constants_parameter, stage.constants_words, constants[index].words.data(), 0);
        if (stage.table_parameter != no_index) {
            auto gpu = views->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += UINT64{stage.table_start} * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            list->SetGraphicsRootDescriptorTable(stage.table_parameter, gpu);
        }
    }
    for (const auto& [parameter, address] : metadata) list->SetGraphicsRootShaderResourceView(parameter, address);
    if (sampler) list->SetGraphicsRootDescriptorTable(plan.sampler_parameter, pass.sampler_heap->GetGPUDescriptorHandleForHeapStart());
    if (plan.export_probe_parameter != no_index) {
        pass.mesh_export_probe = prepare_mesh_export_probe(self, list);
        if (!pass.mesh_export_probe) return "mesh export probe buffer could not be initialized";
        list->SetGraphicsRootUnorderedAccessView(plan.export_probe_parameter, pass.mesh_export_probe->GetGPUVirtualAddress());
    }
    auto& refresh_backings = pass.mesh86_material_refresh_backings;
    refresh_backings.insert(material_refresh.begin(), material_refresh.end());
    if (material_view.resource && material_view.view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
        material_view.view.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW) {
        constexpr UINT record_bytes = 5 * sizeof(UINT);
        const auto at = u64{pass.constants[material_probe.root][material_probe.word]};
        const auto& view = material_view.view.Buffer;
        const auto length = u64{view.NumElements} * sizeof(UINT);
        static LONG sampled;
        if (at <= length && record_bytes <= length - at && first_calls(sampled, 1)) {
            const auto capture = [&](const Mesh86HeapEntry& entry, u64 offset, UINT bytes, x2w_startup::ComputeSnapshot::Part part) {
                const auto state = std::find_if(buffer_states.begin(), buffer_states.end(), [&](const auto& bound) {
                    return bound.first == entry.resource;
                });
                const bool upload = state != buffer_states.end() && state->second;
                return record_compute_buffer_probe(self, entry.resource, entry.view.Buffer.FirstElement * sizeof(UINT) + offset,
                    bytes, mesh_key, InterlockedCompareExchange(&frame_number, 0, 0), 0, upload,
                    {1, part, material_probe.srv, part == x2w_startup::ComputeSnapshot::Part::input &&
                        mesh_material_feedback_enabled()});
            };
            using Part = x2w_startup::ComputeSnapshot::Part;
            const bool sampled_record = capture(material_view, at, record_bytes, Part::input);
            const auto map_bytes = u64{material_slot_map.view.Buffer.NumElements} * sizeof(UINT);
            const bool sampled_map = sampled_record && material_slot_map.resource && map_bytes <= (8u << 20) &&
                capture(material_slot_map, 0, static_cast<UINT>(map_bytes), Part::heap_map);
            log("x2w-mesh86 material probe mesh86=%016llx root=%u word=%u offset=0x%llx srv=t%u record=%u pixelslotmap=%u",
                mesh_key, material_probe.root, material_probe.word, at, material_probe.srv,
                static_cast<unsigned>(sampled_record), static_cast<unsigned>(sampled_map));
        }
    }
    pass.heap_set = false;
    static LONG binds;
    if (first_calls(binds, 32))
        log("x2w-mesh86 native %016llx: bound live resources, physical_views=%zu sampler_heap=%d",
            pass.pipeline->own().mesh86_key, physical_view_count, sampler);
    return nullptr;
} catch (const std::bad_alloc&) {
    return "native Mesh86 resource binding allocation failed";
}
