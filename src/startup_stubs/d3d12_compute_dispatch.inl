// Translated compute programs at Dispatch (list slot 14). A device slot 67 pipeline is a placeholder that keeps
// the key of its published request; gfx2hlsl.py --pending answers the request with <key>.txt (`stage cs`) and
// <key>.cs.cso. Bound from compute tables (slot 35), root CBVs (slot 41), SRVs (slot 43) and UAVs (slot 45): raw
// buffers (`srv <i> buf table <param> <byte>` and `srv <i> buf root <param>` inputs, `uav <i> table <param> <byte>`
// or `uav <i> root <param>` outputs, `uav <i> bufhalf table <param> <byte> bytes <stride>` for typed half stores, or
// `uav <i> packed_d16_x table <param> <byte>` for a one-component packed D16 store; `srv <i> typed table
// <param> <byte> bytes <n>` inputs and `uav <i> typed table <param> <byte> bytes <n>` outputs use a UINT view of
// 32-bit components)
// named by hardware buffer descriptors or 64-bit root SRV addresses, and textures
// (`srv <i> tex1d|tex2d|tex2da|tex3d|texcubearr table <param> <byte>` inputs, `uav <i> tex1d/tex2d/tex2da/tex3d float table <param> <byte> channels <n>` outputs) named
// by the token of a view the title created (device slots 18 and 19). An indexed buffer atomic
// (`uav <i> atomic table <param> <byte>`) is bound only from a slot-19 token view: the view's {stride, count}
// are bound as root constants at b(u + 1), matching the native compute pipeline. `smp`, `smpl` and `smpc` lines become static samplers. Entry
// values come from the compute root constants of slots 37 and 39, or from the descriptor a buffer input or output is
// bound from: its stride and word 3 (`stride`, `descword3`), and word 3, the upper half of word 1 and the record
// count of an output (`uav_descword3`, `uav_stride`, `uav_numrecords`). Any other manifest line makes the translation
// unavailable; a dispatch that cannot be bound completely is refused with one reason and records no Dispatch and
// binds nothing (the upload of an input texture the title filled in memory may already be recorded: it only
// syncs content).

const char* volume_uav_range_error(const D3D12_RESOURCE_DESC& resource, const D3D12_TEX3D_UAV& view)
{
    if (view.MipSlice >= resource.MipLevels) return "an output 3D texture mip is outside the resource";
    const UINT depth = (std::max)(1u, UINT{resource.DepthOrArraySize} >> (std::min)(view.MipSlice, 15u));
    if (view.FirstWSlice >= depth || !view.WSize || (view.WSize != ~0u && view.WSize > depth - view.FirstWSlice))
        return "an output 3D texture W range is outside the mip";
    return nullptr;
}

struct ComputeTranslation {
    // Root parameter and byte offset (views), or parameter and word (entry values). A heap view names the root
    // constant (parameter and word) that indexes its 32-byte record in the list's view heap, or, with word_param
    // set, the table buffer (word_param, word_byte) whose word at byte at + root constant (a, b) * times (a < 0:
    // at alone) is the index. An entry value that is not a root constant names input or output a by its source.
    // input_image_width is width - 1 and input_image_base the most detailed mip of the input texture's view.
    enum Source { root_constant, input_stride, input_word3, input_image_width, input_image_base, output_word3, output_stride,
                  output_records };
    struct Slot {
        int a, b;
        bool texture, heap;
        int word_param = -1, word_byte = 0;
        std::uint32_t at = 0, times = 0;
        Source source = root_constant;
        D3D12_UAV_DIMENSION uav_dimension = D3D12_UAV_DIMENSION_UNKNOWN;
        bool requires_identity_dst_sel = false;
        bool root = false;
        unsigned root_cbv_bytes = 0;
        bool array = false;
        unsigned half_typed_bytes = 0;
        bool packed_d16_x = false;
        unsigned scalar_window = 0;
        bool atomic_uint_texture = false;
        bool uint_texture_store = false;
        bool atomic = false;  // an indexed atomic UAV: {stride, count} root constants at b(u + 1)
        unsigned channels = 4;
        D3D12_SRV_DIMENSION srv_dimension = D3D12_SRV_DIMENSION_UNKNOWN;
        unsigned half_buffer_bytes = 0;
        unsigned typed_bytes = 0;  // `srv <i> typed`: the widest formatted load, 4 bytes per component
        unsigned root_heap_span = 0;  // Nonzero for a raw view selected by a bound root constant.
        bool typed_load = false;  // Texture load and store use this same UAV.
    };
    u64 key = 0;
    int state = 0;                    // 0 not loaded, 1 ready, 2 unavailable
    bool native_attempted = false, native_in_progress = false;
    bool published_in_progress = false;
    x2w_startup::ManifestRetry manifest_retry;  // absent and stale manifests can become ready later
    u64 manifest_mark = 0;                // the cache change mark taken before the last miss's look (cache_change_mark)
    const char* manifest_miss = nullptr;  // what that miss returned
    std::vector<Slot> uds, srvs, uavs;
    std::optional<std::array<UINT, 4>> alternate_outputs;
    UINT heap_srvs = 0;
    unsigned mapped_raw_heap_bytes = 0;  // widest access through the GPU-selected raw heap
    UINT sampler_heap_bytes = 0;  // `smpidx`: the program reads the title's sampler heap (directly indexed) up to this byte
    x2w_startup::TranslatedSamplers samplers;  // static ones only
    x2w_startup::ComPtr<ID3D12RootSignature> root;
    x2w_startup::ComPtr<ID3D12PipelineState> pipeline;
    // A recording can still refer to the published PSO and root after the cache switches to native.
    x2w_startup::ComPtr<ID3D12RootSignature> superseded_root;
    x2w_startup::ComPtr<ID3D12PipelineState> superseded_pipeline;
    const char* unmodelled = nullptr;      // why a manifest that exists cannot be used
    bool logged_token_output = false, logged_bound_token_output = false;
    u64 dispatches = 0, translated = 0;    // census: Dispatch calls with this key bound, and those recorded
    const char* first_refusal = nullptr;   // reason of the first refused call
    bool input_path_logged = false;        // the first time a placed input came from a GPU copy or a title snapshot
    std::uint32_t refusal_words[4] = {};   // the table descriptor that reason was about, if any; a view token's
                                           // last word is replaced by its view format | dimension << 16
    ~ComputeTranslation()
    {
        // The per-process cache is destroyed during DLL detach. A driver may already have shut
        // down when the process is terminating. Explicit unload still releases both references.
        if (x2w_startup::d3d12_process_terminating) {
            pipeline.Detach();
            root.Detach();
            superseded_pipeline.Detach();
            superseded_root.Detach();
        }
    }
};

bool valid_alternate_compute_outputs(const ComputeTranslation& tr)
{
    if (!tr.alternate_outputs) return true;
    const auto& indices = *tr.alternate_outputs;
    if (tr.uavs.size() != indices.size()) return false;
    std::array<bool, 4> used{};
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const auto index = indices[i];
        if (index >= used.size() || used[index]) return false;
        used[index] = true;
        const auto& slot = tr.uavs[index];
        if (!slot.texture || slot.heap || slot.root || slot.a < 0 || slot.b < 0 || slot.typed_load ||
            slot.uav_dimension != D3D12_UAV_DIMENSION_TEXTURE2D ||
            (i < 2 ? slot.channels != 3 || slot.atomic_uint_texture || slot.uint_texture_store : slot.channels != 4))
            return false;
    }
    return true;
}

// Component counts of the float and normalized formats accepted for typed outputs.
unsigned float_output_channels(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_B8G8R8A8_UNORM:
        return 4;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return 3;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM:
        return 2;
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM:
        return 1;
    default:
        return 0;
    }
}

// Published `packed_d16_x` stores one low halfword. native_buffer_store_view accepts R16_FLOAT and
// R16_UINT (both rewritten to R16_UINT) and R32_UINT (stride widened to 4). A descriptor that is
// none of those keeps the half-buffer refusal the one-channel fixture already checks.
const char* packed_d16_x_view_refusal(const std::uint32_t* words, UINT64 offset, UINT64 resource_bytes,
                                      D3D12_UNORDERED_ACCESS_VIEW_DESC& out)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    const unsigned stride_field = words[1] >> 16;
    const unsigned stride = stride_field & 0x3fffu;
    const unsigned word3 = words[3];
    const unsigned format = (word3 >> 12) & 127u;
    const bool unified = (word3 & 0x01000000u) != 0;
    unsigned element = 0;
    if (unified && format == 13) {
        view.Format = DXGI_FORMAT_R16_FLOAT;
        element = 2;
    } else if (unified && format == 11) {
        view.Format = DXGI_FORMAT_R16_UINT;
        element = 2;
    } else if (unified && format == 20) {
        view.Format = DXGI_FORMAT_R32_UINT;
        element = 4;
    }
    // TYPE, reserved, ADD_TID_ENABLE and INDEX_STRIDE, plus SWIZZLE_ENABLE / CACHE_SWIZZLE and OOB_SELECT.
    constexpr unsigned word3_flags = 0xcef80000u;
    const bool flags = (stride_field & 0xc000u) != 0 || (word3 & word3_flags) != 0 || ((word3 >> 28) & 3u) != 0;
    if (flags)
        view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    if (!element || (word3 & 7u) != 4u || stride != element)
        view.Format = DXGI_FORMAT_UNKNOWN;
    const unsigned step = element ? element : 1u;
    if (offset % step)
        return "an output packed D16 buffer is not element-aligned in its resource";
    view.Buffer.FirstElement = static_cast<UINT>(offset / step);
    view.Buffer.NumElements = words[2] ? words[2] : 1u;
    const x2w::ComputeViewBinding binding{x2w::ComputeViewKind::packed_d16_x_uav, 0, 0, 0, 2};
    if (!x2w::native_buffer_store_view(binding, view, resource_bytes))
        return "a half buffer store requires matching format, stride and structured bounds";
    out = view;
    return nullptr;
}

bool half_buffer_descriptor_matches(const std::uint32_t* words, unsigned bytes)
{
    // gfx10 V# with identity selectors for each stored component and structured
    // bounds (OOB_SELECT=0). Swizzled or padded records need a different view.
    const unsigned format = bytes == 2 ? 13 : bytes == 4 ? 29 : 71;
    const unsigned selectors = (1u << (3 * (bytes / 2))) - 1;
    return (words[1] >> 16) == bytes && (words[3] & (0xfffff000u | selectors)) ==
        (0x01000000u | (format << 12) | (0xfacu & selectors));
}
// Channels of a gfx10 unified buffer FORMAT with 32-bit components (UINT, SINT or FLOAT; tools/startup/gfx2hlsl.py
// names the codes): a UINT view of that width reads the bits buffer_load_format returns. 0 for any other FORMAT.
unsigned typed_dword_format_channels(std::uint32_t code)
{
    switch (code) {
    case 20: case 21: case 22: return 1;
    case 62: case 63: case 64: return 2;
    case 72: case 73: case 74: return 3;
    case 75: case 76: case 77: return 4;
    default: return 0;
    }
}

// A hardware descriptor read (`srv <i> typed`) or written (`uav <i> typed`) through a UINT view of 32-bit
// components: FORMAT, stride, the selects of the components used and the bounds mode. Sets channels; returns the
// refusal or null.
const char* typed_dword_descriptor(const std::uint32_t* words, unsigned components, bool output, UINT& channels)
{
    static const char* const reasons[2][4] = {
        {"a typed input FORMAT is not 32 bits per channel", "a typed input stride is not its element size",
         "a typed input DST_SEL is not the identity", "a typed input descriptor is swizzled or not bounds-checked by record"},
        {"a typed output FORMAT is not 32 bits per channel", "a typed output stride is not its element size",
         "a typed output DST_SEL is not the identity", "a typed output descriptor is swizzled or not bounds-checked by record"}};
    const auto& reason = reasons[output];
    channels = typed_dword_format_channels(x2w_startup::formatted_buffer_code(words[3]));
    if (!channels) return reason[0];
    if (((words[1] >> 16) & 0x3fff) != channels * 4) return reason[1];
    for (unsigned c = 0; c < components; ++c)
        if (((words[3] >> (3 * c)) & 7) != 4 + c) return reason[2];
    // Unified FORMAT (RESOURCE_LEVEL 1), structured bounds (OOB_SELECT 0), no swizzle, index stride or ADD_TID.
    if ((words[1] >> 30) || (words[3] & 0xfff80000u) != 0x01000000u) return reason[3];
    return nullptr;
}

// Whether the device stores through a typed buffer UAV of this format (R32G32B32 has no typed UAV, for one).
bool typed_buffer_store_supported(DXGI_FORMAT format)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    constexpr UINT required = D3D12_FORMAT_SUPPORT1_BUFFER | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
    return SUCCEEDED(device_of(the_device)->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
           (support.Support1 & required) == required && (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
}

// The view a translated buffer_load_format_* reads (`srv <i> typed`, a Buffer<uint4>): the title's descriptor
// resolved as a buffer range, retyped to the UINT format of its 32-bit components. Returns the refusal or null.
const char* typed_dword_input_view(Wrapper* self, const std::uint32_t* words, unsigned typed_bytes,
                                   IndirectBufferView& range, D3D12_SHADER_RESOURCE_VIEW_DESC& view)
{
    UINT channels = 0;
    bool deferred_offset = false;
    if (words[0] == view_token_magic) {
        ViewRecord record{};
        const bool known = token_view(words, record);
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        if (known && record.slot == 18 && record.desc_bytes >= ViewRecord::srv_desc_bytes)
            std::memcpy(&desc, record.desc, ViewRecord::srv_desc_bytes);
        deferred_offset = known && record.slot == 18 && record.desc_bytes == sizeof(x2w_startup::BufferSrvByteOffset);
        if (desc.Format) desc.Format = desktop_format(desc.Format);
        channels = x2w_startup::typed_dword_channels(desc);
        if (!channels) return "a typed input token is not a typed buffer view with 32-bit channels";
    } else if (words[0] || words[1] || words[2] || words[3]) {
        // An all-zero descriptor is a null buffer: indirect_table_buffer gives it zeros, read as the program's width.
        if (const char* reason = typed_dword_descriptor(words, typed_bytes / 4, false, channels)) return reason;
    } else {
        channels = 4;  // the 16 zero bytes indirect_table_buffer gives a null buffer, one element
    }
    if (channels * 4 < typed_bytes) return "a typed input has fewer channels than the program reads";
    const char* reason = nullptr;
    const UINT element = channels * 4;
    range = indirect_table_buffer(self, words, false, &reason, 16u << 20, deferred_offset ? element : 4, true,
                                  false, nullptr, nullptr, nullptr, InputBufferUse::compute_heap, true);
    if (reason) return reason;
    // A pending snapshot has offset zero. Its final offset is checked when it is copied.
    const bool stage_copy = IndirectBufferView::needs_aligned_copy(range.source);
    if ((!stage_copy && range.offset % element) || range.bytes < element)
        return "a typed input range does not start at a whole element";
    view = {};
    view.Format = x2w_startup::typed_dword_uint_format(channels);
    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Buffer.FirstElement = stage_copy ? 0 : range.offset / element;
    view.Buffer.NumElements = static_cast<UINT>(range.bytes / element);
    return nullptr;
}

std::unordered_map<u64, ComputeTranslation>& compute_translations() { static std::unordered_map<u64, ComputeTranslation> m; return m; }
CONDITION_VARIABLE compute_publication_changed = CONDITION_VARIABLE_INIT;
LONG compute_dispatches_translated, compute_dispatches_refused, compute_dispatches_untranslated, compute_dispatches_unmodelled;
LONG compute_inputs_gpu_copied, compute_inputs_snapshot, compute_inputs_snapshot_kib;  // inputs by path: this list's GPU copy, a title snapshot

// Whether the adapter runs 32-lane waves: 1 yes, 0 no, -1 the capability query failed.
int adapter_32_lane_waves(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof(waves))))
        return -1;
    return waves.WaveOps && waves.WaveLaneCountMin <= 32 && waves.WaveLaneCountMax >= 32;
}

bool adapter_reports_shader_model_below_6_6(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
           model.HighestShaderModel < D3D_SHADER_MODEL_6_6;
}

// The directly indexed sampler heap needs shader model 6.6 and resource binding tier 3 (tests/native_sampler_heap.cpp).
// A query that fails does not count as lacking: the capability text is only given on a reported shortfall.
bool adapter_lacks_directly_indexed_sampler_heap(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    return adapter_reports_shader_model_below_6_6(device) ||
           (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
            options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3);
}

// The root signature and pipeline of a translation whose entry values and views are filled in. Returns why it is
// unavailable, or null when it is ready.
const char* create_compute_pipeline(ComputeTranslation& tr, ID3D12Device* device, const void* code, std::size_t bytes)
{
    // Parameter 0 keeps one constant for a program without entry values: a constants parameter cannot be empty.
    // One 32-bit-constants parameter per indexed atomic UAV follows the view table, in UAV order.
    std::vector<UINT> atomic_registers;
    for (UINT i = 0; i < tr.uavs.size(); ++i)
        if (tr.uavs[i].atomic) atomic_registers.push_back(i);
    bool serialized = false;
    x2w_startup::ComPtr<ID3DBlob> signature;
    auto flags = tr.sampler_heap_bytes ? D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED
                                       : D3D12_ROOT_SIGNATURE_FLAG_NONE;
    if (tr.mapped_raw_heap_bytes) {
        if (adapter_lacks_directly_indexed_sampler_heap(device))
            return "the adapter cannot directly index the resource heap";
        flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    }
    if (FAILED(x2w_startup::create_translated_root(device, static_cast<UINT>(tr.uds.empty() ? 1 : tr.uds.size()),
            static_cast<UINT>(tr.srvs.size()), tr.samplers, &tr.root, static_cast<UINT>(tr.uavs.size()), false,
            tr.heap_srvs + (tr.mapped_raw_heap_bytes != 0),
            static_cast<UINT>(atomic_registers.size()), atomic_registers.data(),
            flags, &serialized, signature.GetAddressOf())))
        return x2w_startup::compute_root_refusal(tr.sampler_heap_bytes != 0, serialized,
                                                 tr.sampler_heap_bytes != 0 && serialized &&
                                                     adapter_lacks_directly_indexed_sampler_heap(device));
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = tr.root.Get();
    desc.CS = {code, bytes};
    if (signature) x2w_startup::host_pso::remember_root(tr.root.Get(), signature->GetBufferPointer(), signature->GetBufferSize(),
                                                        !tr.samplers.statics.empty());
    if (FAILED(x2w_startup::host_pso::compute(device, desc, tr.pipeline.GetAddressOf())))
        return "pipeline creation failed";  // exact text: the caller adds the adapter capability to it
    tr.state = 1;
    return nullptr;
}

// Startup stream fixtures control the loader and worker with process-local test events.
HANDLE open_compute_test_event(const wchar_t* variable, DWORD access)
{
    wchar_t name[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(variable, name, MAX_PATH);
    return length && length < MAX_PATH ? OpenEventW(access, FALSE, name) : nullptr;
}

void signal_compute_test_event(const wchar_t* variable)
{
    if (HANDLE event = open_compute_test_event(variable, EVENT_MODIFY_STATE)) {
        SetEvent(event);
        CloseHandle(event);
    }
}

// The candidate and device are private to the caller. Returns the reason the translation is unavailable, or null
// when it is ready or still absent.
const char* load_compute_translation(ComputeTranslation& tr, ID3D12Device* device)
{
    tr.state = 2;
    if (HANDLE gate = open_compute_test_event(L"X2W_TEST_PUBLISHED_COMPUTE_GATE", SYNCHRONIZE)) {
        signal_compute_test_event(L"X2W_TEST_PUBLISHED_COMPUTE_ENTERED");
        const DWORD status = WaitForSingleObject(gate, 30000);
        CloseHandle(gate);
        if (status != WAIT_OBJECT_0) return "published compute fixture gate timed out";
    }
    // A retry while no <key>.* name has a change record since the last miss's mark repeats that miss without I/O.
    if (tr.manifest_mark && !cache_key_changed(tr.key, tr.manifest_mark)) {
        tr.manifest_retry.missed(GetTickCount64());
        return tr.manifest_miss;
    }
    // Marked before the first look on disk, so a change that races the looks below sends the next retry to disk.
    const u64 mark = cache_change_mark(tr.manifest_mark != 0);
    const auto miss = [&](const char* reason) {
        tr.manifest_retry.missed(GetTickCount64());
        tr.manifest_mark = mark;
        tr.manifest_miss = reason;
        return reason;
    };
    wchar_t path[MAX_PATH];
    std::string manifest;
    if (!cache_path(path, L"", tr.key, L".txt") || cache_absent(probe_compute_manifest, L"", tr.key, L".txt", true) ||
        !read_text(path, manifest))
        return miss(nullptr);
    // A native manifest from another compiler revision, or an unmarked one without the Python translator's
    // <key>.cs.hlsl, is stale: it is looked for again on the same schedule as an absent one.
    const auto output = x2w::native_compute_output(manifest);
    if (output == x2w::NativeComputeOutput::incompatible)
        return miss("native translation from another compiler revision; rebuild it");
    if (output == x2w::NativeComputeOutput::unmarked) {
        const DWORD attributes = cache_path(path, L"", tr.key, L".cs.hlsl") &&
            !cache_absent(probe_compute_hlsl, L"", tr.key, L".cs.hlsl", true)
            ? GetFileAttributesW(path) : INVALID_FILE_ATTRIBUTES;
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY))
            return miss("native translation without a revision; rebuild it");
    }
    tr.manifest_retry.found();
    tr.manifest_mark = 0;
    unsigned declared_uds = 0, line_number = 0;
    for (std::size_t at = 0; at < manifest.size(); ++line_number) {
        std::size_t end = manifest.find('\n', at);
        if (end == std::string::npos) end = manifest.size();
        std::string line = manifest.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line_number == 0) {
            if (line != "x2w-manifest 2") return "manifest version";
            continue;
        }
        if (line_number == 1) {
            if (line != "stage cs") return "not a compute manifest";
            continue;
        }
        if (line.compare(0, 7, "native ") == 0) continue;
        unsigned i = 0, x = 0, y = 0, z = 0, w = 0;
        int a = 0, b = 0, c = 0, d = 0, used = 0;
        char name[16] = "";
        const auto whole = [&] { return used == static_cast<int>(line.size()); };
        // The manifest names of the Source values after root_constant, in their order.
        const auto source = [&] {
            static const char* const names[] = {"stride", "descword3", "imgwidth", "imgbase", "uav_descword3", "uav_stride",
                                                "uav_numrecords"};
            for (int s = 0; s < 7; ++s)
                if (!std::strcmp(name, names[s])) return static_cast<ComputeTranslation::Source>(s + 1);
            return ComputeTranslation::root_constant;
        };
        const auto uav_dimension = [&] {
            if (!std::strcmp(name, "tex1d")) return D3D12_UAV_DIMENSION_TEXTURE1D;
            if (!std::strcmp(name, "tex2d")) return D3D12_UAV_DIMENSION_TEXTURE2D;
            if (!std::strcmp(name, "tex2da")) return D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            if (!std::strcmp(name, "tex3d")) return D3D12_UAV_DIMENSION_TEXTURE3D;
            return D3D12_UAV_DIMENSION_UNKNOWN;
        };
        const auto srv_dimension = [&] {
            if (!std::strcmp(name, "tex1d")) return D3D12_SRV_DIMENSION_TEXTURE1D;
            if (!std::strcmp(name, "tex2d")) return D3D12_SRV_DIMENSION_TEXTURE2D;
            if (!std::strcmp(name, "tex2da")) return D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            if (!std::strcmp(name, "tex3d")) return D3D12_SRV_DIMENSION_TEXTURE3D;
            // The program declares a TextureCubeArray; the title's TEXTURECUBE view is bound as a one-cube array.
            if (!std::strcmp(name, "texcubearr")) return D3D12_SRV_DIMENSION_TEXTURECUBE;
            return D3D12_SRV_DIMENSION_UNKNOWN;
        };
        if (line.empty() || (std::sscanf(line.c_str(), "group %u %u %u%n", &x, &y, &z, &used) == 3 && whole())) continue;
        if (std::sscanf(line.c_str(), "ud %u%n", &declared_uds, &used) == 1 && whole()) continue;
        // GPU-selected heap textures and raw buffers (view tokens): published by the translator, not bound by this
        // runtime
        // yet. The reader knows the seven word names (baseraw and nullraw belong to raw buffers); every such line is
        // refused here until a runtime fills the views and words.
        const auto token_word = [&] {
            for (const char *known : {"base1d", "base2d", "base2da", "count", "null", "baseraw", "nullraw"})
                if (!std::strcmp(name, known)) return true;
            return false;
        };
        if ((std::sscanf(line.c_str(), "srv %u heaptok%n", &i, &used) == 1 && whole()) ||
            (std::sscanf(line.c_str(), "srv %u heaptokdims%n", &i, &used) == 1 && whole()) ||
            (std::sscanf(line.c_str(), "uav %u heaptokmiss%n", &i, &used) == 1 && whole()) ||
            (std::sscanf(line.c_str(), "udsrc %u heaptok %15s%n", &i, name, &used) == 2 && whole() && token_word()))
            return "heap token textures are not bound yet";
        if (std::sscanf(line.c_str(), "udsrc %u rootconst %d %d%n", &i, &a, &b, &used) == 3 && whole() && i == tr.uds.size())
            tr.uds.push_back({a, b});
        else if (std::sscanf(line.c_str(), "udsrc %u %15s %d%n", &i, name, &a, &used) == 3 && whole() && i == tr.uds.size() &&
                 source() != ComputeTranslation::root_constant)
            tr.uds.push_back({a, 0, false, false, -1, 0, 0, 0, source()});
        else if (std::sscanf(line.c_str(), "srv %u buf table %d %d%n", &i, &a, &b, &used) == 3 && whole() && i == tr.srvs.size())
            tr.srvs.push_back({a, b});
        else if (std::sscanf(line.c_str(), "srv %u buf table %d %d identity_dst_sel%n", &i, &a, &b, &used) == 3 && whole() &&
                 i == tr.srvs.size()) {
            tr.srvs.push_back({a, b});
            tr.srvs.back().requires_identity_dst_sel = true;
        }
        else if (std::sscanf(line.c_str(), "srv %u typed table %d %d bytes %u%n", &i, &a, &b, &x, &used) == 4 && whole() &&
                 i == tr.srvs.size() && x2w::typed_dword_view_bytes(x)) {
            tr.srvs.push_back({a, b});
            tr.srvs.back().typed_bytes = x;
        }
        else if (std::sscanf(line.c_str(), "srv %u buf root %d%n", &i, &a, &used) == 2 && whole() && a >= 0 &&
                 i == tr.srvs.size()) {
            tr.srvs.push_back({a, 0});
            tr.srvs.back().root = true;
        }
        else if (std::sscanf(line.c_str(), "srv %u buf rootcbv %d bytes %u%n", &i, &a, &x, &used) == 3 && whole() &&
                 i == tr.srvs.size() && a >= 0 && a < 16 && x2w::runtime_root_cbv_bytes(x)) {
            tr.srvs.push_back({a, 0});
            tr.srvs.back().root = true;
            tr.srvs.back().root_cbv_bytes = x;
        }
        else if (std::sscanf(line.c_str(), "srv %u buf heap slot %d %d min %u identity %u%n", &i, &a, &b, &x, &y, &used) == 5 &&
                 whole() && i == tr.srvs.size() && a >= 0 && a < 16 && b >= 0 && b < 32 && x && y <= 1) {
            tr.srvs.push_back({a, b, false, true});
            tr.srvs.back().root_heap_span = x;
            tr.srvs.back().requires_identity_dst_sel = y != 0;
        }
        else if (std::sscanf(line.c_str(), "srv %u buf heap rootconst %d %d%n", &i, &a, &b, &used) == 3 && whole() &&
                 i == tr.srvs.size())
            tr.srvs.push_back({a, b, false, true});
        else if (std::sscanf(line.c_str(), "srv %u buf heap word table %d %d at %u%n", &i, &a, &b, &x, &used) == 4 && whole() &&
                 i == tr.srvs.size())
            tr.srvs.push_back({-1, 0, false, true, a, b, x});
        else if (std::sscanf(line.c_str(), "srv %u buf heap word table %d %d at %u rootconst %d %d times %u%n", &i, &a, &b, &x,
                     &c, &d, &y, &used) == 7 && whole() && i == tr.srvs.size())
            tr.srvs.push_back({c, d, false, true, a, b, x, y});
        else if (std::sscanf(line.c_str(), "uav %u table %d %d%n", &i, &a, &b, &used) == 3 && whole() && i == tr.uavs.size())
            tr.uavs.push_back({a, b});
        else if (std::sscanf(line.c_str(), "uav %2u root %2d%n", &i, &a, &used) == 2 && whole() &&
                 i == tr.uavs.size() && a >= 0 && a < 16) {
            tr.uavs.push_back({a, 0});
            tr.uavs.back().root = true;
        }
        else if (std::sscanf(line.c_str(), "uav %u atomic table %d %d%n", &i, &a, &b, &used) == 3 && whole() &&
                 i == tr.uavs.size()) {
            tr.uavs.push_back({a, b});
            tr.uavs.back().atomic = true;
        }
        else if (std::sscanf(line.c_str(), "uav %u typed table %d %d bytes %u%n", &i, &a, &b, &x, &used) == 4 && whole() &&
                 i == tr.uavs.size() && x2w::typed_dword_view_bytes(x)) {
            tr.uavs.push_back({a, b});
            tr.uavs.back().typed_bytes = x;
        }
        else if (std::sscanf(line.c_str(), "uav %u bufhalf table %d %d bytes %u%n", &i, &a, &b, &x, &used) == 4 &&
                 whole() && i == tr.uavs.size() && x2w::native_half_buffer_format(x) != DXGI_FORMAT_UNKNOWN) {
            tr.uavs.push_back({a, b});
            tr.uavs.back().half_buffer_bytes = x;
        }
        else if (std::sscanf(line.c_str(), "uav %u packed_d16_x table %d %d%n", &i, &a, &b, &used) == 3 &&
                 whole() && i == tr.uavs.size()) {
            tr.uavs.push_back({a, b});
            tr.uavs.back().packed_d16_x = true;
        }
        else if (std::sscanf(line.c_str(), "uav %u %15s uint table %d %d channels 1%n", &i, name, &a, &b, &used) == 4 &&
                 whole() && i == tr.uavs.size() && (uav_dimension() == D3D12_UAV_DIMENSION_TEXTURE2D ||
                                                   uav_dimension() == D3D12_UAV_DIMENSION_TEXTURE3D)) {
            tr.uavs.push_back({a, b, true});
            tr.uavs.back().uav_dimension = uav_dimension();
            tr.uavs.back().atomic_uint_texture = true;
        }
        else if (std::sscanf(line.c_str(), "uav %u %15s uint table %d %d channels 1 bits_store%n",
                             &i, name, &a, &b, &used) == 4 && whole() && i == tr.uavs.size() &&
                 (uav_dimension() == D3D12_UAV_DIMENSION_TEXTURE2D || uav_dimension() == D3D12_UAV_DIMENSION_TEXTURE3D)) {
            tr.uavs.push_back({a, b, true});
            tr.uavs.back().uav_dimension = uav_dimension();
            tr.uavs.back().uint_texture_store = true;
        }
        else if (std::sscanf(line.c_str(), "uav %u tex2d float table %d %d channels 4 typed_load%n",
                             &i, &a, &b, &used) == 3 && whole() && i == tr.uavs.size()) {
            tr.uavs.push_back({a, b, true});
            tr.uavs.back().uav_dimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            tr.uavs.back().typed_load = true;
        }
        else if (std::sscanf(line.c_str(), "uav %u tex2d float table %d %d channels 4 zero_broadcast%n",
                             &i, &a, &b, &used) == 3 && whole() && i == tr.uavs.size()) {
            tr.uavs.push_back({a, b, true});
            tr.uavs.back().uav_dimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        }
        else if (std::sscanf(line.c_str(), "uav %u %15s float table %d %d channels %u%n", &i, name, &a, &b, &x, &used) == 5 &&
                 whole() && i == tr.uavs.size() && x >= 1 && x <= 4 && uav_dimension() != D3D12_UAV_DIMENSION_UNKNOWN &&
                 (x == 4 || uav_dimension() != D3D12_UAV_DIMENSION_TEXTURE1D)) {
            tr.uavs.push_back({a, b, true});
            tr.uavs.back().uav_dimension = uav_dimension();
            tr.uavs.back().channels = x;
        }
        else if (std::sscanf(line.c_str(), "uav_alt %u %u %u %u%n", &i, &x, &y, &z, &used) == 4 && whole()) {
            if (tr.alternate_outputs) return "duplicate alternate output declaration";
            tr.alternate_outputs = std::array<UINT, 4>{i, x, y, z};
        }
        else if (std::sscanf(line.c_str(), "srv %u %15s table %d %d%n", &i, name, &a, &b, &used) == 4 && whole() &&
                 i == tr.srvs.size() && srv_dimension() != D3D12_SRV_DIMENSION_UNKNOWN) {
            tr.srvs.push_back({a, b, true});
            tr.srvs.back().srv_dimension = srv_dimension();
        }
        else if (std::sscanf(line.c_str(), "resheap %u %u%n", &x, &y, &used) == 2 && whole()) {
            if (tr.heap_srvs || !x || x > x2w_startup::max_translated_resheap || y != x2w_startup::translated_resheap_space)
                return "a resource heap range outside the supported layout";
            tr.heap_srvs = x;
        }
        // The directly indexed sampler heap (#3076): the span in bytes the program reads, whole 16-byte title entries
        // below the fallback entry (2047) that the translator never reads. Accepted once.
        else if (std::sscanf(line.c_str(), "smpidx %u%n", &x, &used) == 1 && whole()) {
            if (tr.sampler_heap_bytes || !x || x % x2w_startup::title_sampler_stride ||
                x > x2w_startup::title_sampler_stride * x2w_startup::translated_sampler_fallback)
                return "a sampler heap span that is not 16-byte entries below the fallback";
            tr.sampler_heap_bytes = x;
        }
        // A static sampler, decoded as the draw path does: plain (smp), with the descriptor's LOD clamp (smpl) or a
        // comparison one (smpc). Not modelled here: the run-time sampler heap table (smpheap).
        else if (line.rfind("smpheap", 0) == 0) return "a sampler from the sampler heap";
        else if ((std::sscanf(line.c_str(), "smp %u %x %x %x %x%n", &i, &x, &y, &z, &w, &used) == 5 ||
                  std::sscanf(line.c_str(), "smpl %u %x %x %x %x%n", &i, &x, &y, &z, &w, &used) == 5 ||
                  std::sscanf(line.c_str(), "smpc %u %x %x %x %x%n", &i, &x, &y, &z, &w, &used) == 5) && whole() &&
                 i == tr.samplers.statics.size())
            tr.samplers.read_manifest_line(line.c_str());
        else return line.rfind("srv", 0) == 0 ? "a resource that is not a raw table buffer or a 1D/2D/2D-array/3D/cube texture"
                  : line.rfind("uav", 0) == 0 ? "an unsupported compute output view"
                  : line.rfind("udsrc", 0) == 0 ? "an entry value that is not a root constant or a buffer descriptor word"
                  : line.rfind("smp", 0) == 0 ? "a sampler that is not a plain static one" : "an unknown manifest line";
    }
    if (tr.uds.size() != declared_uds || tr.uds.size() > 32 || tr.srvs.size() > 32 ||
        tr.uavs.size() > D3D12_UAV_SLOT_COUNT)
        return "entry value, input or output count";
    if (!valid_alternate_compute_outputs(tr)) return "invalid alternate output declaration";
    UINT atomic_uavs = 0;
    for (const auto& u : tr.uavs) atomic_uavs += u.atomic ? 1u : 0u;
    if (x2w_startup::compute_root_dwords(static_cast<UINT>(tr.uds.size()),
            static_cast<UINT>(tr.srvs.size() + tr.uavs.size() + tr.heap_srvs),
            atomic_uavs, tr.samplers.heap) > x2w_startup::max_translated_root_dwords)
        return "root signature exceeds 64 DWORDs";
    for (const ComputeTranslation::Slot& ud : tr.uds) {
        const auto& slots = ud.source >= ComputeTranslation::output_word3 ? tr.uavs : tr.srvs;
        const bool image_field = ud.source == ComputeTranslation::input_image_width ||
                                 ud.source == ComputeTranslation::input_image_base;
        if (ud.source != ComputeTranslation::root_constant &&
            (ud.a < 0 || static_cast<std::size_t>(ud.a) >= slots.size() || slots[ud.a].root ||
             (image_field ? !slots[ud.a].texture : slots[ud.a].texture)))
            return image_field ? "an image field entry value names a view that is not a texture input"
                               : "an entry value names a descriptor that is not a buffer input or output";
    }
    x2w_startup::ComPtr<ID3DBlob> code;
    if (!cache_path(path, L"", tr.key, L".cs.cso") || FAILED(D3DReadFileToBlob(path, &code))) return "no compiled program";
    if (const char* failure = create_compute_pipeline(tr, device, code->GetBufferPointer(), code->GetBufferSize())) {
        // The manifest does not declare a wave size. Report the adapter capability alongside the PSO failure.
        if (!std::strcmp(failure, "pipeline creation failed")) {
            const int waves = adapter_32_lane_waves(device);
            if (waves < 0) return "pipeline creation failed (adapter wave capability query failed)";
            if (!waves) return "pipeline creation failed (adapter has no 32-lane waves)";
            if (adapter_reports_shader_model_below_6_6(device))
                return "pipeline creation failed (adapter shader model below 6.6)";
        }
        return failure;
    }
    return nullptr;
}

// draw_lock held. The dispatch census belongs to the entry and survives either publication.
void install_compute_translation(ComputeTranslation& tr, ComputeTranslation& candidate)
{
    tr.uds = std::move(candidate.uds);
    tr.srvs = std::move(candidate.srvs);
    tr.uavs = std::move(candidate.uavs);
    tr.alternate_outputs = candidate.alternate_outputs;
    tr.heap_srvs = candidate.heap_srvs;
    tr.mapped_raw_heap_bytes = candidate.mapped_raw_heap_bytes;
    tr.sampler_heap_bytes = candidate.sampler_heap_bytes;
    tr.samplers = std::move(candidate.samplers);
    tr.root = std::move(candidate.root);
    tr.pipeline = std::move(candidate.pipeline);
    tr.state = candidate.state;
}

bool native_compute_maps_raw_heap(u64 key)
{
    static const u64 selected = probe_key("X2W_NATIVE_COMPUTE_RAW_HEAP_KEY");
    static const auto keys = probe_keys("X2W_NATIVE_COMPUTE_RAW_HEAP_KEYS");
    return key && (key == selected || probe_selects(keys, key));
}

u64 copied_object_uav_key()
{
    static const u64 key = probe_key("X2W_COPIED_OBJECT_UAV_KEY");
    return key;
}

bool selected_compute_prewarm(u64 key)
{
    return key && (native_compute_maps_raw_heap(key) || key == copied_object_uav_key());
}

const ProbeKeys& compute_trace_keys()
{
    static const auto keys = probe_keys("X2W_D3D12_TRACE_COMPUTE_KEYS");
    return keys;
}

// X2W_NATIVE_SHADERS=<directory of dxcompiler.dll and dxil.dll>: the first Dispatch of a slot 67 request translates
// it in this process with the C++ compiler (src/gfx1013_compute_native.cpp), without an offline translator running.
// The dispatch path below binds root constants and supported table views.
// The constant sampler words the compiler resolved become static samplers.
// A refusal is logged and leaves the key to the published translations. Runs on the worker below, without draw_lock:
// it reads only tr, the frozen requests and the pack (both locked or read-only) and the device. Returns whether tr is ready.
bool translate_compute_natively(ComputeTranslation& tr, ID3D12Device* device,
                                const std::vector<x2w::ComputeUintUav>& uint_outputs, bool required)
{
#ifdef X2W_NATIVE_SHADERS
    wchar_t sdk[MAX_PATH], path[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(L"X2W_NATIVE_SHADERS", sdk, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    NativeShaderTimer native_work(native_compute_totals);
    if (!cache_path(path, L"req_", tr.key, L".c67")) return false;
    auto refuse_native = [&](const char* reason) {
        tr.uds.clear();
        tr.srvs.clear();
        tr.uavs.clear();
        tr.samplers = {};  // a published manifest read next numbers its sampler lines from 0
        tr.sampler_heap_bytes = 0;
        tr.mapped_raw_heap_bytes = 0;
        tr.root.Reset();
        tr.pipeline.Reset();
        count_native_compute_refusal(reason);
        static LONG logged;
        if (probe_selects(compute_trace_keys(), tr.key) || first_calls(logged, 16))
            log("x2w-draw compute pipeline %016llx not translated natively: %s", tr.key, reason);
        return false;
    };
    try {
        // The request as this runtime published it. The reader checks the six parts against the key in the name.
        // Entry 0: a source-built program starts there, and the frontend reads a capture's v_nop prefix as code.
        auto frozen = frozen_compute_requests().take(tr.key);
        if (frozen) x2w::validate_compute_request_shape(*frozen);
        else frozen.emplace(x2w::read_compute_request(path));
        x2w::NativeComputeShader program;
        const bool mapped_raw_heap = native_compute_maps_raw_heap(tr.key);
        auto result = x2w::ComputePackResult::miss;
        if (const auto* pack = mapped_raw_heap || !uint_outputs.empty() ? nullptr : runtime_compute_pack()) {
            std::string diagnostic;
            result = pack->lookup(*frozen, 0, program, diagnostic);
            if (result == x2w::ComputePackResult::unsupported) {
                InterlockedIncrement(&compute_pack_refused);
                return refuse_native(diagnostic.c_str());
            }
            InterlockedIncrement(result == x2w::ComputePackResult::prepared ? &compute_pack_prepared : &compute_pack_misses);
        }
        if (result == x2w::ComputePackResult::miss)
            program = mapped_raw_heap ? x2w::translate_compute_mapped_raw_heap(*frozen, 0, uint_outputs)
                                      : x2w::translate_compute(*frozen, 0, true, uint_outputs);
        if (program.heap_token_word_count != 0)
            throw std::runtime_error("heap token textures are not bound yet");
        for (const auto& block : program.constants)
            for (unsigned word = 0; word < block.count; ++word)
                tr.uds.push_back({static_cast<int>(block.root_parameter), static_cast<int>(word)});
        for (const auto& source : program.stride_sources) {
            const auto kind = source.writable ? x2w::ComputeViewKind::raw_buffer_uav : x2w::ComputeViewKind::raw_vector_srv;
            const bool present = std::any_of(program.bindings.begin(), program.bindings.end(), [&](const auto& view) {
                return view.kind == kind && view.shader_register == source.shader_register && view.array_count == 1;
            });
            if (!present) throw std::runtime_error("descriptor stride source has no matching fixed raw buffer view");
            ComputeTranslation::Slot slot{};
            slot.a = static_cast<int>(source.shader_register);
            slot.source = source.writable ? ComputeTranslation::output_stride : ComputeTranslation::input_stride;
            tr.uds.push_back(slot);
        }
        for (const auto& [srv, field] : program.image_fields) {
            const bool present = std::any_of(program.bindings.begin(), program.bindings.end(), [srv = srv](const auto& view) {
                return view.kind == x2w::ComputeViewKind::texture_srv && view.shader_register == srv &&
                       view.image_dimension == 1 && view.array_count == 1;
            });
            if (!present) throw std::runtime_error("image field source is not a bound texture SRV");
            ComputeTranslation::Slot slot{};
            slot.a = static_cast<int>(srv);
            slot.source = field ? ComputeTranslation::input_image_base : ComputeTranslation::input_image_width;
            tr.uds.push_back(slot);
        }
        if (tr.uds.size() > 32) throw std::runtime_error("more than 32 entry values");
        // Directly indexed sampler heap (#3076): one heap_sampler binding records the span in bytes
        // the program reads (whole 16-byte title entries below the fallback entry 2047) and is not a
        // view register. Extract it before sorting and checking SRV/UAV registers.
        for (auto at = program.bindings.begin(); at != program.bindings.end();) {
            if (at->kind != x2w::ComputeViewKind::heap_sampler) {
                ++at;
                continue;
            }
            if (tr.sampler_heap_bytes || at->root_parameter != x2w::compute_sampler_heap ||
                at->shader_register != 0 || at->array_count != 1 || !at->required_bytes ||
                at->required_bytes % x2w_startup::title_sampler_stride ||
                at->required_bytes > x2w_startup::title_sampler_stride * x2w_startup::translated_sampler_fallback)
                throw std::runtime_error("a sampler heap span that is not 16-byte entries below the fallback");
            tr.sampler_heap_bytes = at->required_bytes;
            at = program.bindings.erase(at);
        }
        std::sort(program.bindings.begin(), program.bindings.end(),
                  [](const auto& a, const auto& b) { return a.shader_register < b.shader_register; });
        for (const auto& view : program.bindings) {
            if (view.kind == x2w::ComputeViewKind::root_buffer_uav) {
                if (!x2w::runtime_root_buffer_uav(view) || view.root_parameter >= 16 || view.shader_register != tr.uavs.size())
                    throw std::runtime_error("root buffer UAV shape is not bound for a natively translated program");
                tr.uavs.push_back({static_cast<int>(view.root_parameter), 0});
                tr.uavs.back().root = true;
                continue;
            }
            using Kind = x2w::ComputeViewKind;
            if (mapped_raw_heap && view.kind == Kind::heap_buffer_srv) {
                if (tr.mapped_raw_heap_bytes || view.root_parameter != x2w::compute_resource_heap ||
                    view.shader_register || view.array_count != 1 || !view.required_bytes)
                    throw std::runtime_error("a GPU-selected raw buffer has an unsupported heap binding");
                tr.mapped_raw_heap_bytes = view.required_bytes;
                continue;
            }
            if (view.kind == Kind::root_indexed_buffer_srv) {
                if (view.root_parameter >= 16 || view.byte_offset >= 128 || view.byte_offset % 4 || !view.required_bytes ||
                    view.array_count != 1 || view.shader_register != tr.srvs.size())
                    throw std::runtime_error("root-selected buffer SRV shape is not bound for a natively translated program");
                tr.srvs.push_back({static_cast<int>(view.root_parameter), static_cast<int>(view.byte_offset / 4), false, true});
                tr.srvs.back().root_heap_span = view.required_bytes;
                tr.srvs.back().requires_identity_dst_sel = view.requires_identity_dst_sel;
                continue;
            }
            const unsigned channels = x2w::exact_texture_uav_channels(view.kind);
            const bool typed_load = view.kind == Kind::float_2d_load_store_uav;
            const bool zero_broadcast = view.kind == Kind::zero_2d_store_uav;
            const bool four_channel = view.kind == Kind::texture_uav || view.kind == Kind::half4_texture_uav;
            const bool uint_texture_store = view.kind == Kind::uint_texture_store_uav;
            const bool uint_texture_output = view.kind == Kind::uint_texture_uav || uint_texture_store;
            const bool texture_output = four_channel || channels || uint_texture_output || typed_load || zero_broadcast;
            const bool packed_x = view.kind == Kind::packed_d16_x_uav;
            const bool half_typed = packed_x || view.kind == Kind::half_buffer_uav;
            // Bind the same texture SRV dimensions that format_compute_runtime_manifest publishes
            // (1D/2D/2D-array/3D, 2D/2D-array comparison, D16 sample, and cube as TextureCubeArray).
            auto srv_dimension = D3D12_SRV_DIMENSION_UNKNOWN;
            if (view.kind == Kind::texture_srv || view.kind == Kind::d16_sample_srv) {
                switch (view.image_dimension) {
                case 0: srv_dimension = D3D12_SRV_DIMENSION_TEXTURE1D; break;
                case 1: srv_dimension = D3D12_SRV_DIMENSION_TEXTURE2D; break;
                case 2: srv_dimension = D3D12_SRV_DIMENSION_TEXTURE3D; break;
                case 5: srv_dimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; break;
                }
            } else if (view.kind == Kind::comparison_texture_srv) {
                if (view.image_dimension == 1) srv_dimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                else if (view.image_dimension == 5) srv_dimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            } else if (view.kind == Kind::cube_sample_srv && view.image_dimension == 3) {
                srv_dimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            }
            const bool texture_input = srv_dimension != D3D12_SRV_DIMENSION_UNKNOWN;
            const bool atomic = view.kind == Kind::indexed_atomic_uav;
            // buffer_load_format_* / buffer_store_format_*: a UINT view of 32-bit components, as `srv/uav <i> typed`.
            const bool typed = (view.kind == Kind::typed_buffer_srv || view.kind == Kind::typed_buffer_uav) &&
                               x2w::typed_dword_view_bytes(view.required_bytes);
            const bool root_cbv = x2w::runtime_root_cbv(view);
            const bool root_srv = view.kind == Kind::root_buffer_srv && view.byte_offset == 0 &&
                                  !view.requires_identity_dst_sel && !x2w::is_root_cbv(view);
            const bool output = texture_output || view.kind == Kind::raw_buffer_uav || half_typed || atomic ||
                                view.kind == Kind::typed_buffer_uav;
            auto dimension = D3D12_UAV_DIMENSION_UNKNOWN;
            if (texture_output) {
                switch (view.image_dimension) {
                case 0: if (four_channel) dimension = D3D12_UAV_DIMENSION_TEXTURE1D; break;
                case 1: dimension = D3D12_UAV_DIMENSION_TEXTURE2D; break;
                case 2: dimension = D3D12_UAV_DIMENSION_TEXTURE3D; break;
                case 5: if (!uint_texture_output) dimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; break;
                }
            }
            auto& slots = output ? tr.uavs : tr.srvs;
            const bool supported = view.kind == Kind::raw_buffer_uav || half_typed || view.kind == Kind::raw_vector_srv ||
                                    x2w::accepts_cbv_window(view.kind) || texture_input || atomic || typed || root_srv || root_cbv ||
                                   dimension != D3D12_UAV_DIMENSION_UNKNOWN;
            if (!supported || ((typed_load || zero_broadcast) && dimension != D3D12_UAV_DIMENSION_TEXTURE2D) ||
                view.array_count != 1 ||
                view.root_parameter >= 16 || view.shader_register != slots.size())
                throw std::runtime_error("view kind " + std::to_string(static_cast<unsigned>(view.kind)) +
                                         " is not bound for a natively translated program");
            slots.push_back({static_cast<int>(view.root_parameter), static_cast<int>(view.byte_offset),
                             texture_input || texture_output});
            auto& slot = slots.back();
            slot.root = root_srv || root_cbv;
            if (root_cbv) slot.root_cbv_bytes = view.required_bytes;
            slot.uav_dimension = dimension;
            if (texture_input) slot.srv_dimension = srv_dimension;
            if (channels)
                slot.channels = channels;
            slot.half_typed_bytes = half_typed ? view.required_bytes : 0;
            slot.typed_bytes = typed ? view.required_bytes : 0;
            slot.packed_d16_x = packed_x;
            slot.atomic = atomic;
            slot.atomic_uint_texture = uint_texture_output && !uint_texture_store;
            slot.uint_texture_store = uint_texture_store;
            slot.typed_load = typed_load;
            // An MTBUF byte window needs identity channel order, as on the published route (identity_dst_sel).
            slot.requires_identity_dst_sel = view.requires_identity_dst_sel;
            if (x2w::accepts_cbv_window(view.kind))
                slot.scalar_window = view.required_bytes;
        }
        // Static samplers in register order, flagged as the manifest writer names them: smpc, else smpl, else smp.
        // The compiler has already refused sampler words that are not constants (a sampler read from memory).
        for (const auto& sampler : program.samplers) {
            tr.samplers.statics.push_back(sampler.words);
            tr.samplers.comparison.push_back(sampler.comparison);
            tr.samplers.lod_limits.push_back(sampler.explicit_lod && !sampler.comparison);
        }
        if (const auto& outputs = program.alternate_texture_outputs)
            tr.alternate_outputs = std::array<UINT, 4>{outputs->float3[0], outputs->float3[1],
                                                      outputs->packed[0], outputs->packed[1]};
        if (!valid_alternate_compute_outputs(tr))
            throw std::runtime_error("invalid native alternate output declaration");
        if (tr.uds.size() > 32 || tr.srvs.size() > 32 || tr.uavs.size() > D3D12_UAV_SLOT_COUNT)
            throw std::runtime_error("more entry values, inputs or outputs than the dispatch path binds");
        UINT atomic_uavs = 0;
        for (const auto& u : tr.uavs) atomic_uavs += u.atomic ? 1u : 0u;
        if (x2w_startup::compute_root_dwords(static_cast<UINT>(tr.uds.size()),
                static_cast<UINT>(tr.srvs.size() + tr.uavs.size() + tr.heap_srvs),
                atomic_uavs, tr.samplers.heap) > x2w_startup::max_translated_root_dwords)
            throw std::runtime_error("root signature exceeds 64 DWORDs");
        // Direct modules use shader model 6.6 with WaveSize(32).
        if (adapter_32_lane_waves(device) != 1)
            throw std::runtime_error("the adapter has no 32-lane waves");
        if (adapter_reports_shader_model_below_6_6(device))
            throw std::runtime_error("the adapter reports shader model below 6.6");
        // Each serial pool owns its own compiler interfaces. The SDK module
        // is shared, while a required shader can assemble and validate even
        // when the background compiler is occupied. The interfaces outlive
        // callbacks; a static destructor must not release DXC after unload.
        x2w::ShaderDxilCompiler* compiler;
        if (required) {
            static auto* const worker = new x2w::ShaderDxilCompiler(x2w::ShaderDxilCompiler::runtime_worker(sdk));
            compiler = worker;
        } else {
            static auto* const worker = new x2w::ShaderDxilCompiler(x2w::ShaderDxilCompiler::runtime_worker(sdk));
            compiler = worker;
        }
        const auto shader = compile_native_shader(native_compute_totals, *compiler, program.dxil_ir, L"cs_6_6",
                                                    std::filesystem::path(path).parent_path() / L"native");
        if (const char* failure = create_compute_pipeline(tr, device, shader.dxil.data(), shader.dxil.size()))
            throw std::runtime_error(failure);
        log("x2w-draw compute pipeline %016llx translated natively: %zu entry values, %zu inputs, %zu outputs (frontend %s)", tr.key,
            tr.uds.size(), tr.srvs.size(), tr.uavs.size(),
            result == x2w::ComputePackResult::prepared ? "prepared" : "live");
        if (!uint_outputs.empty())
            log("x2w-draw compute pipeline %016llx: compiled variant for %zu R32_UINT outputs", tr.key, uint_outputs.size());
        return true;
    } catch (const std::exception& error) {
        return refuse_native(error.what());
    }
#else
    (void)tr;
    (void)device;
    (void)uint_outputs;
    (void)required;
    return false;
#endif
}

// A thread-pool work item: translates one key in process without draw_lock, so no title thread waits for it, then
// stores the result in the key's entry under draw_lock. A published translation is usable until a native result
// replaces it, and stays usable if native compilation is refused.
// Each queued item holds a reference on this module, released when its callback returns, so a FreeLibrary while
// items are queued or running unloads the module only after the last one (no wait in DllMain, no unmapped code).
struct NativeComputeWork {
    u64 key;
    x2w_startup::ComPtr<ID3D12Device> device;
    HMODULE module = nullptr;
    ComputeTranslation* variant = nullptr;
    const std::vector<x2w::ComputeUintUav>* uint_outputs = nullptr;
    u64 queued_ms = 0;
    bool required = false;
};

void CALLBACK translate_compute_natively_work(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work)
{
    const std::unique_ptr<NativeComputeWork> job(static_cast<NativeComputeWork*>(context));
    const u64 key = job->key;
    const u64 started_ms = GetTickCount64();
    // X2W_TEST_NATIVE_COMPUTE_DELAY_MS=<n>: a slow translation, for the fixture that checks no Dispatch waits for it.
    static const DWORD delay_ms = [] {
        char value[16]{};
        const DWORD length = GetEnvironmentVariableA("X2W_TEST_NATIVE_COMPUTE_DELAY_MS", value, sizeof(value));
        return length && length < sizeof(value) ? static_cast<DWORD>(std::strtoul(value, nullptr, 10)) : DWORD{0};
    }();
    if (!job->variant) {
        if (delay_ms) Sleep(delay_ms);
        if (HANDLE gate = open_compute_test_event(L"X2W_TEST_NATIVE_COMPUTE_GATE", SYNCHRONIZE)) {
            signal_compute_test_event(L"X2W_TEST_NATIVE_COMPUTE_ENTERED");
            WaitForSingleObject(gate, 30000);
            CloseHandle(gate);
        }
    }
    ComputeTranslation candidate;
    candidate.key = key;
    const std::vector<x2w::ComputeUintUav> none;
    const bool ready = translate_compute_natively(candidate, job->device.Get(), job->uint_outputs ? *job->uint_outputs : none,
                                                   job->required);
    AcquireSRWLockExclusive(&draw_lock);
    auto found = compute_translations().find(key);
    auto* destination = job->variant ? job->variant : found != compute_translations().end() ? &found->second : nullptr;
    if (destination) {
        auto& tr = *destination;
        tr.native_in_progress = false;
        if (ready) {
            tr.superseded_root = std::move(tr.root);
            tr.superseded_pipeline = std::move(tr.pipeline);
            install_compute_translation(tr, candidate);
            tr.manifest_retry.found();
            tr.unmodelled = nullptr;
        }
        WakeAllConditionVariable(&compute_publication_changed);
    }
    ReleaseSRWLockExclusive(&draw_lock);
    static const bool trace_variants = x2w_local::env_on("X2W_D3D12_COMPUTE_OUTPUT_TRACE");
    if (job->variant && trace_variants)
        log("x2w-compute-uint variant key=%016llx outputs=%zu queued_ms=%llu work_publish_ms=%llu ready=%u",
            key, job->uint_outputs->size(), started_ms - job->queued_ms, GetTickCount64() - started_ms, unsigned(ready));
    if (!job->variant) signal_compute_test_event(L"X2W_TEST_NATIVE_COMPUTE_DONE");
    FreeLibraryWhenCallbackReturns(instance, job->module);
    CloseThreadpoolWork(work);
}

// Whether X2W_NATIVE_SHADERS names a compiler directory (read once).
bool native_compute_enabled()
{
#ifdef X2W_NATIVE_SHADERS
    static const bool enabled = [] {
        wchar_t sdk[MAX_PATH];
        const DWORD length = GetEnvironmentVariableW(L"X2W_NATIVE_SHADERS", sdk, MAX_PATH);
        return length && length < MAX_PATH;
    }();
    return enabled;
#else
    return false;
#endif
}

// Required first-use variants cannot wait behind any base translation. Selected
// producers have higher priority within the base pool, without occupying the
// dedicated variant worker when a selected producer is already running.
struct NativeComputeQueue {
    TP_CALLBACK_ENVIRON environment{};
    TP_CALLBACK_ENVIRON first_use{};
    bool ready = false;

    NativeComputeQueue()
    {
        PTP_POOL pool = CreateThreadpool(nullptr);
        if (!pool) return;
        SetThreadpoolThreadMaximum(pool, 1);
        if (!SetThreadpoolThreadMinimum(pool, 1)) {
            CloseThreadpool(pool);
            return;
        }
        InitializeThreadpoolEnvironment(&environment);
        InitializeThreadpoolEnvironment(&first_use);
        SetThreadpoolCallbackPool(&environment, pool);
        SetThreadpoolCallbackPool(&first_use, pool);
        SetThreadpoolCallbackPriority(&environment, TP_CALLBACK_PRIORITY_LOW);
        SetThreadpoolCallbackPriority(&first_use, TP_CALLBACK_PRIORITY_HIGH);
        ready = true;
    }

    static NativeComputeQueue& for_required(bool needed)
    {
        if (needed) {
            static NativeComputeQueue required;
            return required;
        }
        static NativeComputeQueue background;
        return background;
    }
};

bool submit_native_compute(u64 key, ID3D12Device* device, ComputeTranslation* variant = nullptr,
                           const std::vector<x2w::ComputeUintUav>* uint_outputs = nullptr)
{
    const bool required = variant != nullptr;
    auto& queue = NativeComputeQueue::for_required(required);
    const bool priority = required || selected_compute_prewarm(key);
    if (!queue.ready) return false;
    // The callback owns this job and both references once the work is submitted.
    auto job = std::unique_ptr<NativeComputeWork>(new (std::nothrow) NativeComputeWork{
        key, x2w_startup::ComPtr<ID3D12Device>{device}, nullptr, variant, uint_outputs, GetTickCount64(), required});
    if (!job) return false;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&submit_native_compute),
                            &job->module))
        return false;
    PTP_WORK work = CreateThreadpoolWork(translate_compute_natively_work, job.get(),
                                         priority ? &queue.first_use : &queue.environment);
    if (!work) {
        FreeLibrary(job->module);
        return false;
    }
    job.release();
    SubmitThreadpoolWork(work);
    return true;
}

void queue_native_compute(ComputeTranslation& tr, ID3D12Device* device)
{
    if (tr.native_attempted || !native_compute_enabled()) return;
    tr.native_attempted = true;
    tr.native_in_progress = submit_native_compute(tr.key, device);
}

// A shader can be rebound with different texture formats. The base and its
// native variants keep their own PSOs for the lifetime of recorded lists.
const char* select_compute_uint_outputs(const Pass& pass, ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type, ComputeTranslation*& tr)
{
#ifdef X2W_NATIVE_SHADERS
    std::vector<x2w::ComputeUintUav> outputs;
    for (const auto& slot : tr->uavs) {
        if (!slot.texture || slot.heap || slot.root || slot.atomic_uint_texture || slot.uint_texture_store || slot.typed_load ||
            slot.a < 0 || slot.b < 0 ||
            (slot.uav_dimension != D3D12_UAV_DIMENSION_TEXTURE2D && slot.uav_dimension != D3D12_UAV_DIMENSION_TEXTURE3D))
            continue;
        const auto entry = pass.compute_tables.table(slot.a).record(static_cast<u64>(slot.b), 32);
        std::uint32_t words[8]{};
        ViewRecord record{};
        bool created = false;
        if (!entry || !copy_title_bytes(words, reinterpret_cast<const void*>(entry), sizeof(words)) ||
            words[0] != view_token_magic || !token_view(words, record, &created) ||
            record.slot != 19 || record.desc_bytes < ViewRecord::uav_desc_bytes)
            continue;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        std::memcpy(&view, record.desc, ViewRecord::uav_desc_bytes);
        view.Format = desktop_format(view.Format);
        if (view.ViewDimension != slot.uav_dimension) continue;
        bool stencil = false;
        if (!created && view.Format == DXGI_FORMAT_R8_UINT) {
            const auto* wrapper = as_wrapper(reinterpret_cast<const void*>(record.resource));
            const auto* info = wrapper && wrapper->own().kind == resource_kind ? resource_info(wrapper) : nullptr;
            stencil = info && depth_plane_uav_candidate(wrapper, sanitized(info->console), view, type) == DepthUavPlane::stencil;
        }
        const bool regular_uint = created && slot.channels == 4 &&
            (view.Format == DXGI_FORMAT_R32_UINT ||
             (view.Format == DXGI_FORMAT_R8_UINT && view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D));
        if (stencil || regular_uint) {
            outputs.push_back({static_cast<unsigned>(slot.a), static_cast<unsigned>(slot.b),
                               view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D ? 2u : 1u});
        }
    }
    if (outputs.empty()) return nullptr;
    if (!native_compute_enabled()) return "an R32_UINT image store needs native format specialization";
    std::sort(outputs.begin(), outputs.end());
    outputs.erase(std::unique(outputs.begin(), outputs.end()), outputs.end());

    // Entries are never erased. The worker uses their stable addresses and the
    // draw lock protects publication. Binding below rechecks the actual views.
    static std::map<std::pair<u64, std::vector<x2w::ComputeUintUav>>, ComputeTranslation> variants;
    const auto [entry, added] = variants.try_emplace(std::make_pair(tr->key, std::move(outputs)));
    auto& variant = entry->second;
    if (added) {
        variant.key = tr->key;
        variant.native_in_progress = submit_native_compute(tr->key, device, &variant, &entry->first.second);
    }
    // The producer can run just once. Wait for the first use of a new format
    // combination instead of losing that dispatch while the worker compiles.
    while (variant.native_in_progress)
        if (!SleepConditionVariableSRW(&compute_publication_changed, &draw_lock, INFINITE, 0))
            return "waiting for the compute UAV format variant failed";
    if (variant.state != 1) return "the R32_UINT compute variant is unavailable";
    tr = &variant;
#else
    (void)pass;
    (void)device;
    (void)type;
    (void)tr;
#endif
    return nullptr;
}

std::array<UINT, 2> incompatible_alternate_outputs(const Pass& pass, const ComputeTranslation& tr)
{
    constexpr std::array<UINT, 2> none{UINT_MAX, UINT_MAX};
    if (!tr.alternate_outputs) return none;
    const auto& indices = *tr.alternate_outputs;
    if (!tr.uavs[indices[2]].uint_texture_store || !tr.uavs[indices[3]].uint_texture_store) return none;
    struct View {
        u64 resource{};
        UINT mip{};

        bool operator==(const View& other) const { return resource == other.resource && mip == other.mip; }
    };
    std::array<View, 4> views{};
    for (std::size_t i = 0; i < views.size(); ++i) {
        const auto& slot = tr.uavs[indices[i]];
        const auto entry = pass.compute_tables.table(slot.a).record(static_cast<u64>(slot.b), 32);
        UINT words[8]{};
        ViewRecord record{};
        bool created = false;
        if (!entry || !copy_title_bytes(words, reinterpret_cast<const void*>(entry), sizeof(words)) ||
            words[0] != view_token_magic || !token_view(words, record, &created) || !created ||
            record.slot != 19 || record.desc_bytes < ViewRecord::uav_desc_bytes || !record.resource || record.counter)
            return none;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        std::memcpy(&view, record.desc, ViewRecord::uav_desc_bytes);
        if (desktop_format(view.Format) != DXGI_FORMAT_R32_UINT || view.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D ||
            view.Texture2D.PlaneSlice) return none;
        views[i] = {record.resource, view.Texture2D.MipSlice};
    }
    if (views[0] == views[1]) return none;
    // The compiler proved that these pairs are exclusive and the only GPU
    // writes. If the incompatible RGB arm is selected, both stores are no-ops.
    if ((views[0] == views[2] && views[1] == views[3]) || (views[0] == views[3] && views[1] == views[2]))
        return {indices[0], indices[1]};
    return none;
}

void prewarm_selected_compute(u64 key, ID3D12Device* device) try
{
    if (!device || !selected_compute_prewarm(key) || !native_compute_enabled()) return;
    x2w_startup::ExclusiveNoteLock guard(draw_lock);
    auto& tr = compute_translations()[key];
    tr.key = key;
    queue_native_compute(tr, device);
} catch (const std::bad_alloc&) {
    // The first dispatch can still queue compilation.
}

// Enter and return with draw_lock held. At most one Dispatch loads a published candidate for a key.
// Cache entries are never erased, so their addresses stay valid when other threads insert keys.
// draw_lock is released while this Dispatch waits for another one's load and while it loads, so the caller,
// record_translated_dispatch, gives up the lock between its pre-checks and its recording. That is safe because
// nothing it computed before the call depends on state another thread can change meanwhile: the list type, group
// counts and compute root belong to this list, which only the recording thread uses; draw_heap is never replaced
// once created; tr is a stable reference; and the device is held below. After the lock is reacquired, tr.state is
// read again, so a native result that arrived meanwhile wins, and the caller reads tr's slots, root and pipeline
// only after this returns.
void ensure_published_compute(ComputeTranslation& tr, ID3D12Device* device)
{
    while (tr.published_in_progress && tr.state != 1) {
        if (!SleepConditionVariableSRW(&compute_publication_changed, &draw_lock, INFINITE, 0)) return;
    }
    if (tr.state && !tr.manifest_retry.due(GetTickCount64())) return;
    if (native_shaders_only()) {
        tr.state = 2;
        tr.manifest_retry.found();
        return;
    }

    tr.published_in_progress = true;
    {
        ComputeTranslation candidate;
        candidate.key = tr.key;
        candidate.manifest_retry = tr.manifest_retry;
        const x2w_startup::ComPtr<ID3D12Device> device_hold{device};
        ReleaseSRWLockExclusive(&draw_lock);
        try {
            candidate.unmodelled = load_compute_translation(candidate, device_hold.Get());
        } catch (...) {
            // Any exception: the key must not stay marked as loading, or its next Dispatch would wait forever.
            candidate.state = 2;
            candidate.manifest_retry.missed(GetTickCount64());
            candidate.unmodelled = "published compute translation load failed";
        }
        const auto entries = candidate.uds.size(), inputs = candidate.srvs.size(), outputs = candidate.uavs.size();
        AcquireSRWLockExclusive(&draw_lock);
        const bool publish = tr.state != 1;  // a native result may have arrived while this candidate was loading
        if (publish) {
            tr.state = candidate.state;
            tr.manifest_retry = candidate.manifest_retry;
            tr.unmodelled = candidate.unmodelled;
            if (candidate.state == 1) install_compute_translation(tr, candidate);
        }
        tr.published_in_progress = false;
        WakeAllConditionVariable(&compute_publication_changed);
        ReleaseSRWLockExclusive(&draw_lock);
        if (publish && candidate.state == 1)
            log("x2w-draw compute pipeline %016llx translated: %zu entry values, %zu inputs, %zu outputs",
                candidate.key, entries, inputs, outputs);
        if (publish && candidate.unmodelled)
            log("x2w-draw compute pipeline %016llx not translated: %s", candidate.key, candidate.unmodelled);
        // Release failed or superseded candidates and the device outside draw_lock as well.
    }
    AcquireSRWLockExclusive(&draw_lock);
}

// Resolve a compute root SRV (`srv <i> buf root <param>`) from the guest address recorded by slot 43 for <param>
// to the end of its backing upload allocation or aliased placed buffer (up to the 16 MiB compute raw buffer limit).
IndirectBufferView compute_root_srv_buffer(Wrapper* self, const Pass& pass, int param, std::uint32_t (&words)[8],
                                           const char** why)
{
    const auto refuse = [why](const char* reason) {
        if (why) *why = reason;
        return IndirectBufferView{};
    };
    if (why) *why = nullptr;
    const auto* root_params = pass.compute_root_wrapper ? root_info(pass.compute_root_wrapper) : nullptr;
    if (!root_params || param < 0 || static_cast<std::size_t>(param) >= root_params->size() ||
        static_cast<std::size_t>(param) >= pass.compute_root_srvs.size() ||
        (*root_params)[param].type != D3D12_ROOT_PARAMETER_TYPE_SRV)
        return refuse("a compute root input is not a shader resource view parameter");
    if (!(pass.compute_root_srv_set & (u64{1} << param)))
        return refuse("a compute root SRV was not set since the compute root");
    const u64 address = pass.compute_root_srvs[param];
    words[0] = static_cast<std::uint32_t>(address);
    words[1] = static_cast<std::uint32_t>(address >> 32);
    if (!address) return refuse("a compute root SRV has a null address");
    if (address % 4) return refuse("a compute root SRV address is not 4-byte aligned");
    constexpr u64 limit = 16u << 20;
    if (const auto allocation = list_upload_tail(self, address); allocation.resource) {
        if (allocation.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT)
            return refuse("a compute root SRV range is not 16-byte aligned in its resource");
        const u64 bytes = (std::min)(allocation.bytes, limit) & ~u64{3};
        if (bytes < 4)
            return refuse("a compute root SRV has fewer than 4 aligned bytes in its upload allocation");
        words[2] = static_cast<std::uint32_t>(bytes);
        return {allocation.resource, allocation.offset, bytes, 0, true};
    }
    Wrapper* device = self->own().list_device;
    const auto first = placed_buffer_range(device, address, 4);
    if (first.reject) return refuse("a compute root SRV crosses the end of a placed buffer");
    if (!first.owner) return refuse("a compute root SRV is in title memory outside any placed buffer");
    if (!InterlockedCompareExchange(&first.owner->own().refs, 0, 0))
        return refuse("a compute root SRV's resource is released");
    const auto* info = resource_info(first.owner);
    if (!info || info->initial_state != D3D12_RESOURCE_STATE_COMMON)
        return refuse("a compute root SRV's resource was not created in the common state");
    const u64 base = reinterpret_cast<u64>(first.owner->own().title_memory);
    if (!base || address < base || address - base >= info->bytes)
        return refuse("a compute root SRV range is outside its desktop buffer");
    const u64 offset = address - base;
    const bool unaligned = offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT != 0;
    if (unaligned && (offset % 4 || !mesh86_material_refresh_on()))
        return refuse("a compute root SRV range is not 16-byte aligned in its resource");
    const u64 bytes = (std::min)(info->bytes - offset, limit) & ~u64{3};
    if (bytes < 4)
        return refuse("a compute root SRV has fewer than 4 aligned bytes in its placed buffer");
    const auto placed = placed_buffer_range(device, address, bytes);
    if (placed.reject || placed.owner != first.owner)
        return refuse("a compute root SRV crosses the end of a placed buffer");
    auto* native = static_cast<ID3D12Resource*>(placed.owner->own().real);
    bool gpu_copy = !placed.alias && native && indirect_table_copied_gpu_range(self, native, offset, bytes);
    if (!placed.alias && !gpu_copy && !mesh86_material_refresh_on()) {
        if (!x2w_coherent_placed::refresh_enabled())
            return refuse("a compute root SRV is in a placed buffer that does not alias title memory");
        if (native && x2w_coherent_placed::is_gpu_written(native))
            return refuse("a compute root SRV is in a placed buffer with mixed GPU and CPU writes");
        if (native && base && readable_window(address, static_cast<std::size_t>(bytes)) >= bytes) {
            D3D12_HEAP_PROPERTIES props{};
            D3D12_HEAP_FLAGS hflags{};
            const u64 width = native->GetDesc().Width;
            auto* cmd_list = static_cast<ID3D12GraphicsCommandList*>(self->own().real);
            if (cmd_list && offset <= width && bytes <= width - offset &&
                SUCCEEDED(native->GetHeapProperties(&props, &hflags)) && props.Type == D3D12_HEAP_TYPE_DEFAULT) {
                std::vector<x2w_startup::ComPtr<ID3D12Resource>> local_keepalive;
                if (x2w_coherent_placed::refresh_range(device_of(device), cmd_list, native, base, width,
                                                       offset, bytes, nullptr, local_keepalive)) {
                    gpu_copy = true;
                } else {
                    return refuse("a compute root SRV is in a placed buffer that does not alias title memory");
                }
            } else {
                return refuse("a compute root SRV is in a placed buffer that does not alias title memory");
            }
        } else {
            return refuse("a compute root SRV is in a placed buffer that does not alias title memory");
        }
    }
    x2w_startup::ComPtr<ID3D12Device> native_device;
    if (!native || FAILED(native->GetDevice(IID_PPV_ARGS(native_device.GetAddressOf()))) ||
        native_device.Get() != device_of(device))
        return refuse("a compute root SRV's resource is on another device");
    const auto desc = native->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        offset > desc.Width || bytes > desc.Width - offset)
        return refuse("a compute root SRV range is outside its desktop buffer");
    words[2] = static_cast<std::uint32_t>(bytes);
    int source = 0;
    if ((placed.alias || gpu_copy) && unaligned) {
        source = IndirectBufferView::aligned_gpu_copy;
    } else if (!placed.alias && !gpu_copy) {
        if (info->placement != Placement::copied_buffer || info->bytes != desc.Width ||
            mesh86_has_possible_desktop_material_writer(native) ||
            linear_buffers().adopt(native_device.Get(), native, placed.owner->own().title_memory, desc.Width, nullptr,
                                   offset, bytes) != S_OK)
            return refuse("a compute root SRV has no coherent copied buffer");
        source = unaligned ? IndirectBufferView::aligned_refresh_copy : IndirectBufferView::placed_material_refresh;
    }
    return {native, offset, bytes, 0, false, source};
}

bool prepare_copied_compute_uav(Wrapper* list, const Wrapper* owner, ID3D12Resource* resource, UINT64 width)
{
    if (!mesh86_material_refresh_on() || !owner || !resource ||
        !InterlockedCompareExchange(&owner->own().refs, 0, 0) ||
        mesh86_has_possible_desktop_material_writer(resource)) return false;
    const auto* info = resource_info(owner);
    if (!info || info->placement != Placement::copied_buffer || info->placement_device != list->own().list_device ||
        info->bytes != width || width % 4) return false;
    if (linear_buffers().has_preserved_compute_uav(resource)) return true;
    return linear_buffers().adopt(device_of(list->own().list_device), resource, owner->own().title_memory,
                                  width, nullptr, 0, 0, true) == S_OK;
}

// A guest root UAV supplies only an address. Use the registered resource tail as the bounded raw view.
const char* compute_root_uav_buffer(Wrapper* self, const Pass& pass, int param, IndirectBufferView& view,
                                    bool& mixed_copied_output)
{
    const auto* params = pass.compute_root_wrapper ? root_info(pass.compute_root_wrapper) : nullptr;
    if (!params || param < 0 || static_cast<std::size_t>(param) >= params->size() ||
        static_cast<std::size_t>(param) >= pass.compute_root_uavs.size() ||
        (*params)[param].type != D3D12_ROOT_PARAMETER_TYPE_UAV)
        return "a compute root output is not an unordered access view parameter";
    if (!(pass.compute_root_uav_set & (u64{1} << param)))
        return "a compute root UAV was not set since the compute root";
    const u64 address = pass.compute_root_uavs[param];
    if (!address) return "a compute root UAV has a null address";
    constexpr u64 alignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
    if (address % alignment) return "a compute root UAV address is not 16-byte aligned";
    auto* device = self->own().list_device;
    const auto first = placed_buffer_range(device, address, 4);
    if (first.reject) return "a compute root UAV range overlaps or crosses active placements";
    if (!first.owner) return "a compute root UAV is outside any placed buffer";
    if (!first.alias && !mesh86_material_refresh_on())
        return "a compute root UAV is in a placed buffer that does not alias title memory";
    if (!InterlockedCompareExchange(&first.owner->own().refs, 0, 0))
        return "a compute root UAV's resource is released";
    const auto* info = resource_info(first.owner);
    if (!info || info->initial_state != D3D12_RESOURCE_STATE_COMMON)
        return "a compute root UAV's resource was not created in the common state";
    const u64 base = reinterpret_cast<u64>(first.owner->own().title_memory);
    if (!base || address < base || address - base >= info->bytes)
        return "a compute root UAV range is outside its placement";
    const u64 offset = address - base;
    if (offset % alignment) return "a compute root UAV range is not 16-byte aligned in its resource";
    const u64 bytes = info->bytes - offset;
    if (!bytes || bytes % 4) return "a compute root UAV range is not whole dwords";
    if (bytes / 4 > (u64{1} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP))
        return "a compute root UAV range exceeds the D3D12 buffer view element limit";
    const auto placed = placed_buffer_range(device, address, bytes);
    if (placed.reject || placed.owner != first.owner || placed.alias != first.alias)
        return "a compute root UAV range overlaps or crosses active placements";
    auto* resource = static_cast<ID3D12Resource*>(first.owner->own().real);
    if (!resource) return "a compute root UAV has no desktop buffer";
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset >= desc.Width || bytes > desc.Width - offset)
        return "a compute root UAV range is outside its desktop buffer";
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return "a compute root UAV buffer has no unordered access";
    bool writable = false;
    x2w_local::outside_run_breaks([&] {
        writable = x2w_local::committed_writable(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes));
    });
    if (!writable) return "a compute root UAV range is not writable title memory";
    if (!placed.alias && !prepare_copied_compute_uav(self, placed.owner, resource, desc.Width))
        return "a compute root UAV has no coherent copied buffer";
    mixed_copied_output = !placed.alias;
    view = {resource, offset, bytes, 0, false};
    return nullptr;
}

// A slot-19 token identifies a view, not a four-dword gfx1013 buffer descriptor.
struct ComputeTokenOutput {
    ID3D12Resource* resource{};
    u64 offset{}, bytes{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    D3D12_RESOURCE_DESC backing{};
    Placement placement{};
    bool created{};
    bool mixed_copied_output{};
    u64 guest_base{}, guest_resource{}, counter{}, desktop_gpuva{};
    UINT description_bytes{};
};

const char* compute_token_output(Wrapper* list, const std::uint32_t* words, ComputeTokenOutput& output, u64 key,
                                 bool mapped_raw_heap = false, bool prepare_copied = true)
{
    ViewRecord record{};
    AcquireSRWLockShared(&note_lock);
    if (words[1] < view_records().size()) {
        record = view_records()[words[1]];
        output.created = view_materialized()[words[1]] != 0;
    }
    ReleaseSRWLockShared(&note_lock);
    if (words[2] != 19 || words[3] || record.slot != 19)
        return "an output token does not identify a slot-19 UAV";
    output.guest_resource = record.resource;
    output.description_bytes = record.desc_bytes;
    output.counter = record.counter;
    // The guest record is ViewRecord::uav_desc_bytes wide whatever the desktop struct is: the Agility
    // SDK 1.620.2 header makes D3D12_UNORDERED_ACCESS_VIEW_DESC 48 bytes where the in-box header and
    // the record use 40. Zero-initialised view{} keeps the tail defined, and the static_asserts below
    // hold the desktop struct to at least the record width.
    if (record.desc_bytes >= ViewRecord::uav_desc_bytes)
        std::memcpy(&output.view, record.desc, ViewRecord::uav_desc_bytes);
    auto* owner = as_wrapper(reinterpret_cast<void*>(record.resource));
    auto* resource = owner && owner->own().kind == resource_kind ? static_cast<ID3D12Resource*>(owner->own().real) : nullptr;
    const ResourceInfo* info = owner && owner->own().kind == resource_kind ? resource_info(owner) : nullptr;
    if (info) {
        output.placement = info->placement;
        output.guest_base = reinterpret_cast<u64>(owner->own().title_memory);
        output.backing = info->console;
    }
    if (!output.created || !record.resource || record.counter || record.desc_bytes < ViewRecord::uav_desc_bytes)
        return "an output token lacks a materialized explicit counterless UAV";
    if (output.view.ViewDimension != D3D12_UAV_DIMENSION_BUFFER || !info ||
        info->console.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        return "a raw buffer writer was bound to a non-buffer UAV";
    if (!resource) return "an output token has no desktop resource";
    if (!InterlockedCompareExchange(&owner->own().refs, 0, 0)) return "an output token names a released resource";
    x2w_startup::ComPtr<ID3D12Device> device;
    if (FAILED(resource->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || device.Get() != device_of(list->own().list_device))
        return "an output UAV belongs to a different device";
    output.backing = resource->GetDesc();
    if (output.backing.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        return "a raw buffer writer was bound to a non-buffer backing";
    if (!(output.backing.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        info->initial_state != D3D12_RESOURCE_STATE_COMMON)
        return "an output token's backing lacks tracked UAV access";
    if (trace_compute_outputs()) output.desktop_gpuva = resource->GetGPUVirtualAddress();
    const auto& view = output.view.Buffer;
    const bool raw = view.Flags == D3D12_BUFFER_UAV_FLAG_RAW && output.view.Format == DXGI_FORMAT_R32_TYPELESS &&
                     !view.StructureByteStride;
    const bool structured = view.Flags == D3D12_BUFFER_UAV_FLAG_NONE && output.view.Format == DXGI_FORMAT_UNKNOWN &&
                            view.StructureByteStride;
    const bool typed = view.Flags == D3D12_BUFFER_UAV_FLAG_NONE && !view.StructureByteStride;
    const UINT element = raw ? 4 : structured ? view.StructureByteStride :
                         typed ? x2w_startup::typed_buffer_format_bytes(desktop_format(output.view.Format)) : 0;
    if (!element || view.CounterOffsetInBytes || view.FirstElement > UINT64_MAX / element)
        return "an output UAV has no supported byte interval";
    output.offset = view.FirstElement * element;
    output.bytes = u64{view.NumElements} * element;
    // Each refused interval has its own reason. The width test comes first: the end test subtracts the offset.
    if (!output.bytes) return "an output UAV interval is empty";
    if (output.bytes % 4) return "an output UAV interval is not whole dwords";
    // The token's buffer is bound in place (no copy), so the limit is the D3D12 buffer view element count, as for the
    // input views of #2477: for the title's own view, and for the R32 raw UAV of bytes / 4 elements made from it.
    constexpr u64 max_elements = u64{1} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP;
    if (view.NumElements > max_elements || output.bytes / 4 > max_elements)
        return "an output UAV interval exceeds the D3D12 buffer view element limit";
    if (output.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) return "an output UAV interval is not 16-byte aligned in its buffer";
    if (output.offset > output.backing.Width) return "an output UAV interval starts past its buffer";
    if (output.bytes > output.backing.Width - output.offset) return "an output UAV interval crosses the end of its buffer";
    const auto base = reinterpret_cast<u64>(owner->own().title_memory);
    if (base) {
        if (output.offset > UINT64_MAX - base) return "an output UAV placement address overflows";
        const auto placed = placed_buffer_range(list->own().list_device, base + output.offset, output.bytes);
        if (placed.reject) return "an output UAV range overlaps or crosses active placements";
        if (placed.owner != owner) return "an output UAV range no longer resolves to its token owner";
        // A slot-19 token identifies an object. For a complete view its committed
        // backing is the host buffer used by subsequent object-based GPU commands.
        // Partial views need an adopted backing that can keep GPU-authored
        // words when the CPU refreshes neighboring data.
        static const bool copied_views = x2w_local::env_on("X2W_COPIED_OBJECT_UAV");
        if (placed.alias != resource) {
            if (info->placement != Placement::copied_buffer)
                return "an output token's backing does not uniquely alias its guest byte interval";
            if (element % 4 == 0 && prepare_copied &&
                prepare_copied_compute_uav(list, owner, resource, output.backing.Width)) {
                output.mixed_copied_output = true;
            } else if (output.offset || output.bytes != info->bytes || output.bytes != output.backing.Width) {
                return "an output UAV covers only part of a copied placement";
            } else if (!copied_views && !mapped_raw_heap && (!key || key != copied_object_uav_key())) {
                return "a whole copied output UAV requires X2W_COPIED_OBJECT_UAV";
            }
        }
    } else {
        D3D12_HEAP_PROPERTIES heap{};
        D3D12_HEAP_FLAGS flags{};
        if (FAILED(resource->GetHeapProperties(&heap, &flags)) || heap.Type != D3D12_HEAP_TYPE_DEFAULT)
            return "an output UAV without guest shadow is not on the default heap";
    }
    output.resource = resource;
    return nullptr;
}

enum class ComputeHeapViewKind { raw_srv, srv, default_srv, raw_uav, uav, default_uav };

struct ComputeHeapView {
    ID3D12Resource* resource{};
    u64 offset{}, bytes{};
    ComputeHeapViewKind kind{};
    std::array<unsigned char, (std::max)(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC),
                                       sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC))> description{};

    bool operator==(const ComputeHeapView& other) const
    {
        return resource == other.resource && offset == other.offset && bytes == other.bytes &&
            kind == other.kind && description == other.description;
    }
};

void write_compute_heap_view(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dest, const ComputeHeapView& view)
{
    switch (view.kind) {
    case ComputeHeapViewKind::raw_srv:
        buffer_view(dest, view.resource, view.offset, static_cast<std::size_t>(view.bytes));
        return;
    case ComputeHeapViewKind::srv: {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc;
        std::memcpy(&desc, view.description.data(), sizeof(desc));
        device->CreateShaderResourceView(view.resource, &desc, dest);
        return;
    }
    case ComputeHeapViewKind::default_srv:
        device->CreateShaderResourceView(view.resource, nullptr, dest);
        return;
    case ComputeHeapViewKind::raw_uav: {
        D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        desc.Buffer.FirstElement = view.offset / 4;
        desc.Buffer.NumElements = static_cast<UINT>(view.bytes / 4);
        desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(view.resource, nullptr, &desc, dest);
        return;
    }
    case ComputeHeapViewKind::uav: {
        D3D12_UNORDERED_ACCESS_VIEW_DESC desc;
        std::memcpy(&desc, view.description.data(), sizeof(desc));
        device->CreateUnorderedAccessView(view.resource, nullptr, &desc, dest);
        return;
    }
    case ComputeHeapViewKind::default_uav:
        device->CreateUnorderedAccessView(view.resource, nullptr, nullptr, dest);
        return;
    }
}

struct RawComputeHeapView {
    ID3D12Resource* resource;
    u64 offset, bytes;
    bool operator==(const RawComputeHeapView& other) const
    {
        return resource == other.resource && offset == other.offset && bytes == other.bytes;
    }
};

// The recording retains all referenced buffers and the immutable heap. The
// last heap's exact layout is only compared while that recording is open.
struct PublishedRawComputeHeap {
    x2w_startup::RawHeapMapIdentity map;
    std::vector<ComputeHeapView> fixed;
    std::vector<RawComputeHeapView> raw;
    x2w_startup::ComPtr<ID3D12DescriptorHeap> heap;
};

// Both callers have an open list and a slot 67 request. The indirect caller has checked the signature and argument range.
struct MappedComputeHeap {
    x2w_startup::ComPtr<ID3D12DescriptorHeap> descriptors;
    UploadReservation slot_map;
    std::size_t map_bytes = 0;
    std::vector<RawComputeHeapView> views;
    bool reads_argument = false;
    // Rows: logical slot, result, packed entry, backing VA, original view offset and length.
    std::vector<std::array<u64, 6>> snapshot;
    // Rows: logical slot, one-based reason, four guest descriptor words.
    std::vector<std::array<UINT, 6>> unresolved;
    std::vector<const char*> unresolved_reasons;
};

const char* finish_compute_raw_heap(Wrapper* self, Pass& pass, MappedComputeHeap& result,
                                   std::vector<ComputeHeapView> fixed) try
{
    using x2w_startup::RawHeapDiagnostic;
    const auto diagnostic = x2w_startup::raw_heap_diagnostic();
    const x2w_startup::RawHeapMapIdentity map{result.slot_map.resource, result.slot_map.offset,
                                             result.slot_map.generation, result.map_bytes};
    const auto& previous = pass.published_raw_compute_heap;
    if (diagnostic != RawHeapDiagnostic::full && previous && previous->map == map &&
        previous->fixed == fixed && previous->raw == result.views) {
        result.descriptors = previous->heap;
        if (diagnostic != RawHeapDiagnostic::none)
            log("x2w-draw raw heap descriptors: reused=1 fixed=%zu raw=%zu fill-ns=0", fixed.size(), result.views.size());
        return nullptr;
    }

    auto* device = device_of(self->own().list_device);
    for (const auto& view : fixed)
        if (view.resource && !retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(view.resource)))
            return "a fixed compute heap view could not be retained";
    const D3D12_DESCRIPTOR_HEAP_DESC layout{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        static_cast<UINT>(2 + fixed.size() + result.views.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    LARGE_INTEGER begin{}, end{};
    {
        ReleaseSRWLockExclusive(&draw_lock);
        struct Reacquire { ~Reacquire() { AcquireSRWLockExclusive(&draw_lock); } } reacquire;
        if (diagnostic != RawHeapDiagnostic::none) QueryPerformanceCounter(&begin);
        if (FAILED(device->CreateDescriptorHeap(&layout, IID_PPV_ARGS(&result.descriptors))))
            return "the physical raw descriptor heap could not be allocated";
        auto dest = result.descriptors->GetCPUDescriptorHandleForHeapStart();
        buffer_view(dest, nullptr, 0, 4);
        for (const auto& view : fixed) {
            dest.ptr += draw_heap_increment;
            write_compute_heap_view(device, dest, view);
        }
        dest.ptr += draw_heap_increment;
        buffer_view(dest, result.slot_map.resource, result.slot_map.offset, result.map_bytes);
        for (const auto& view : result.views) {
            dest.ptr += draw_heap_increment;
            buffer_view(dest, view.resource, view.offset, static_cast<std::size_t>(view.bytes));
        }
        if (diagnostic != RawHeapDiagnostic::none) QueryPerformanceCounter(&end);
    }
    if (!retain_with_recording(self, result.descriptors)) return "the physical raw descriptor heap could not be retained";
    if (diagnostic != RawHeapDiagnostic::none) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        log("x2w-draw raw heap descriptors: reused=0 fixed=%zu raw=%zu fill-ns=%llu", fixed.size(), result.views.size(),
            (end.QuadPart - begin.QuadPart) * 1000000000ull / frequency.QuadPart);
    }
    constexpr std::size_t max_cached_views = 128u << 10;
    if (diagnostic != RawHeapDiagnostic::full && result.views.size() <= max_cached_views) {
        try {
            pass.published_raw_compute_heap = std::make_shared<PublishedRawComputeHeap>(PublishedRawComputeHeap{
                map, std::move(fixed), std::move(result.views), result.descriptors});
        } catch (const std::bad_alloc&) {
            // The recording already owns the heap; only the optional reuse is lost.
        }
    }
    return nullptr;
} catch (const std::bad_alloc&) {
    return "the physical raw descriptor heap's staging allocation failed";
}

struct ComputeRawSlotMap {
    std::vector<UINT> words;

    std::size_t bytes() const { return words.size() * sizeof(UINT); }
    bool operator==(const ComputeRawSlotMap& other) const { return words == other.words; }
};

D3D12_RESOURCE_STATES compute_srv_state(ID3D12Resource* resource, ID3D12Resource* argument)
{
    return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
           (argument && resource == argument ? D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT : D3D12_RESOURCE_STATE_COMMON);
}

bool raw_heap_candidate(const UINT* words)
{
    if (words[0] == view_token_magic) {
        // Content tokens carry their view kind. ID tokens can change backing
        // without a descriptor write, so resolve those during projection.
        return !x2w_startup::is_view_content(words) || (words[2] & 0xffu) == 18;
    }
    // Hardware records share the heap with textures and samplers. Only a
    // verified linear buffer with identity selectors can become a raw SRV.
    UINT channels;
    return words[2] && !typed_dword_descriptor(words, 4, false, channels);
}

unsigned classify_title_view_heap_record(const UINT* words)
{
    using Cache = x2w_startup::ComputeRawHeapCache;
    if (words[0] == view_token_magic) {
        if (!x2w_startup::is_view_content(words)) return Cache::raw_buffer | Cache::image;
        return raw_heap_candidate(words) ? Cache::raw_buffer : 0u;
    }
    const auto type = words[3] >> 28;
    const bool image = (type == 8 || type == 9 || type == 13) && (words[0] || (words[1] & 255));
    return (raw_heap_candidate(words) ? Cache::raw_buffer : 0u) | (image ? Cache::image : 0u);
}

// A successful full-page check proves every view of that page in this dispatch.
// Keep the pinned generation in this projection only. Later dispatches select
// their own generation, and submission checks the physical aliases again.
struct RawAddressReads {
    struct Page {
        std::shared_ptr<LeasedComputeRead> lease;
        std::optional<bool> aliases_clear;
        bool attempted = false;
    };
    struct Range {
        x2w_startup::ComPtr<ID3D12Resource> backing;
        std::shared_ptr<LeasedComputeRead> lease;
        u64 offset;
    };
    std::unordered_map<u64, Page> pages;
    std::map<std::tuple<u64, u64, u64>, Range> ranges;
    std::map<std::pair<u64, u64>, std::optional<bool>> range_aliases;
    std::shared_ptr<const ResourceAddressIndex::OwnerCoverage> coverage;
    x2w_local::ReadablePageProbe refresh_probe;
    UINT page_hits = 0, range_checks = 0, range_hits = 0, alias_batches = 0, batched_leases = 0;

    static u64 lease_page(const IndirectBufferView& view)
    {
        constexpr u64 page_bytes = x2w_startup::XMemReadPage::bytes;
        const auto address = view.snapshot_address;
        const auto offset = address % page_bytes;
        if (view.address_owner->own().unplaced_title_type != MEM_MAPPED ||
            view.bytes > page_bytes - offset || offset % sizeof(UINT) != 0) return 0;
        return address - offset;
    }

    template<class Entries>
    void query_page_aliases(Wrapper* device, const Entries& pending)
    {
        const auto module = GetModuleHandleW(L"xmem.dll");
        const auto query = module ? reinterpret_cast<X2WXMemQuerySnapshots>(
            GetProcAddress(module, "x2w_xmem_query_snapshot_ranges")) : nullptr;
        if (!query) return;

        std::array<X2WXMemSnapshotQuery, x2w_xmem_snapshot_query_limit> requests{};
        std::array<std::array<X2WXMemSnapshotAliases::Span, x2w_xmem_tracked_views - 1>,
                   x2w_xmem_snapshot_query_limit> spans{};
        std::size_t count = 0;
        const auto flush = [&] {
            if (!count) return;
            std::array<std::shared_ptr<LeasedComputeRead>, x2w_xmem_snapshot_query_limit> leases;
            {
                const std::lock_guard lock(unplaced_buffer_mutex);
                const auto existing = compute_address_pages.find(device);
                if (existing != compute_address_pages.end()) {
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto known = existing->second.find(requests[i].address);
                        if (known == existing->second.end()) continue;
                        leases[i] = known->second.lock();
                        if (leases[i]) requests[i].lease = leases[i]->pin.lease_id();
                    }
                }
            }
            if (query(requests.data(), count, TRUE)) {
                ++alias_batches;
                for (std::size_t i = 0; i < count; ++i) {
                    const auto& request = requests[i];
                    const auto conflicts = [&](const auto& span) {
                        return compute_address_conflicts(span.address, span.bytes, coverage.get());
                    };
                    auto& entry = pages.at(request.address);
                    entry.aliases_clear = request.valid && request.aliases.count <= spans[i].size() &&
                        !compute_address_conflicts(request.address, request.bytes, coverage.get()) &&
                        std::none_of(spans[i].begin(), spans[i].begin() + request.aliases.count, conflicts);
                    if (*entry.aliases_clear && request.lease_matches && leases[i])
                        entry.lease = std::move(leases[i]);
                }
            }
            count = 0;
        };
        constexpr u64 page_bytes = x2w_startup::XMemReadPage::bytes;
        for (const auto& entry : pending) {
            if (IndirectBufferView::needs_refresh(entry.view.source)) continue;
            const auto page = lease_page(entry.view);
            if (!page || !pages.try_emplace(page).second) continue;
            requests[count] = {page, page_bytes, {spans[count].data(), spans[count].size()}, FALSE, 0, FALSE};
            if (++count == requests.size()) flush();
        }
        flush();
    }

    // Views without a reusable page lease can still use their exact range.
    // Submit-time validation checks these ranges again before they are copied.
    template<class Entries>
    void query_range_aliases(const Entries& pending)
    {
        const auto module = GetModuleHandleW(L"xmem.dll");
        const auto query = module ? reinterpret_cast<X2WXMemQuerySnapshots>(
            GetProcAddress(module, "x2w_xmem_query_snapshot_ranges")) : nullptr;
        if (!query) return;

        using Result = decltype(range_aliases)::iterator;
        std::array<Result, x2w_xmem_snapshot_query_limit> results{};
        std::array<X2WXMemSnapshotQuery, x2w_xmem_snapshot_query_limit> requests{};
        std::array<std::array<X2WXMemSnapshotAliases::Span, x2w_xmem_tracked_views - 1>,
                   x2w_xmem_snapshot_query_limit> spans{};
        std::size_t count = 0;
        const auto flush = [&] {
            if (!count) return;
            if (query(requests.data(), count, TRUE)) {
                ++alias_batches;
                for (std::size_t i = 0; i < count; ++i) {
                    const auto& request = requests[i];
                    const auto conflicts = [&](const auto& span) {
                        return compute_address_conflicts(span.address, span.bytes, coverage.get());
                    };
                    results[i]->second = (request.valid || !request.aliases.tracked) &&
                        request.aliases.count <= spans[i].size() &&
                        !compute_address_conflicts(request.address, request.bytes, coverage.get()) &&
                        std::none_of(spans[i].begin(), spans[i].begin() + request.aliases.count, conflicts);
                }
            }
            count = 0;
        };
        for (const auto& entry : pending) {
            const auto& view = entry.view;
            if (view.source != IndirectBufferView::address_compute_read) continue;
            constexpr u64 page_bytes = x2w_xmem_writeback_page_bytes;
            const auto address = view.snapshot_address;
            if (!view.bytes || view.bytes > UINT64_MAX - address || view.bytes > page_bytes - address % page_bytes)
                continue;
            if (const auto page = pages.find(lease_page(view)); page != pages.end() && page->second.lease)
                continue;
            const auto [result, inserted] = range_aliases.try_emplace(std::pair{address, view.bytes});
            if (!inserted) continue;
            results[count] = result;
            requests[count] = {address, view.bytes, {spans[count].data(), spans[count].size()}, FALSE};
            if (++count == requests.size()) flush();
        }
        flush();
    }

    const char* resolve(Wrapper* device, IndirectBufferView& view, const char*& why,
                        x2w_startup::ComPtr<ID3D12Resource>& mirror, std::shared_ptr<LeasedComputeRead>& lease)
    {
        constexpr u64 page_bytes = x2w_startup::XMemReadPage::bytes;
        auto* owner = view.address_owner;
        const auto address = view.snapshot_address;
        const auto page_offset = address % page_bytes;
        if (const auto page = lease_page(view)) {
            auto& entry = pages[page];
            const bool attempted = entry.attempted;
            // The expanded window is useful only if XMem can lease it. An
            // ordinary mapping still uses the independently checked view range.
            if (!attempted) {
                entry.attempted = true;
                const bool aliases_clear = entry.aliases_clear ? *entry.aliases_clear :
                    compute_address_readable(page, page_bytes, coverage.get(), true);
                if (aliases_clear && x2w_local::probe_readable(page, page_bytes) == page_bytes) {
                    if (entry.lease) ++batched_leases;
                    else entry.lease = compute_address_page_lease(device, page);
                } else {
                    entry.lease.reset();
                }
            }
            if (entry.lease) {
                page_hits += attempted;
                lease = entry.lease;
                mirror = lease->backing;
                view.offset = page_offset;
                return nullptr;
            }
        }

        // A competing owner elsewhere in the page must not reject a disjoint
        // view. Use the original checks for that range and for non-XMem reads.
        // Identical windows can reuse this dispatch's proof. The descriptor
        // owner is resolved before this lookup and the queue revalidates the
        // selected ranges and physical aliases at submission.
        const auto key = std::tuple{reinterpret_cast<u64>(owner), address, view.bytes};
        const auto found = ranges.lower_bound(key);
        if (found != ranges.end() && found->first == key) {
            mirror = found->second.backing;
            lease = found->second.lease;
            view.offset = found->second.offset;
            ++range_hits;
            return nullptr;
        }
        ++range_checks;
        const auto* info = resource_info(owner);
        if (!info || view.offset > info->console.Width || view.bytes > info->console.Width - view.offset) {
            why = "an address-only compute SRV has no live buffer range";
            return nullptr;
        }
        const auto width = info->console.Width;
        constexpr u64 refresh_page = 4096;
        const auto begin = view.offset & ~(refresh_page - 1);
        const auto last = view.offset + view.bytes - 1;
        const auto end = last + (std::min)(width - last, refresh_page - last % refresh_page);
        // Discard overlapping or unavailable XMem views before touching their CPU pages.
        const auto aliases = range_aliases.find({address, view.bytes});
        const bool readable = aliases != range_aliases.end() && aliases->second ? *aliases->second :
            compute_address_readable(address, view.bytes, coverage.get());
        if (!readable)
            why = "an address-only compute SRV has an inaccessible or overlapping range";
        else if (!refresh_probe.covers(address - (view.offset - begin), static_cast<std::size_t>(end - begin)))
            why = "an address-only compute SRV's refresh pages are no longer readable";
        if (why) return nullptr;
        if (FAILED(compute_address_mirror(device, owner, address, view.bytes, view.offset, mirror, lease)))
            return "the address-only compute SRV mirror could not be allocated or tracked";
        ranges.emplace_hint(found, key, Range{mirror, lease, view.offset});
        return nullptr;
    }
};

// A content token's decoded request is independent of the current physical
// page. Keep only the request here; RawAddressReads still selects and checks
// the live lease and physical aliases for every dispatch.
struct RawComputeAddressSeed {
    std::array<UINT, x2w_startup::ComputeRawHeapCache::record_words> words;
    IndirectBufferView view;
    const void* title;
    const void* desktop;
    const Wrapper* deferred_device;

    bool matches(const UINT* current, const Wrapper* device) const
    {
        if (!std::equal(words.begin(), words.end(), current)) return false;
        auto& owner = view.address_owner->own();
        if (!owner.unplaced_srv_backing || owner.title_memory != title || owner.real != desktop ||
            owner.deferred_address_srv_device != deferred_device || (deferred_device && deferred_device != device) ||
            InterlockedCompareExchange(&owner.refs, 0, 0) <= 0) return false;
        const auto* info = resource_info(view.address_owner);
        return info && view.offset <= info->console.Width && view.bytes <= info->console.Width - view.offset;
    }
};

struct RawComputeAddressSeeds {
    std::weak_ptr<x2w_startup::ComputeRawHeapCache> heap;
    std::unordered_map<UINT, RawComputeAddressSeed> slots;
};

// Project the logical raw SRVs into a private, recording-owned descriptor heap. A later change to
// the title's descriptor memory must not overwrite the descriptors of an already recorded dispatch.
const char* map_compute_raw_heap(Wrapper* self, const Pass& pass, unsigned min_bytes, UINT fixed,
                                 const std::unordered_set<ID3D12Resource*>& excluded, ID3D12Resource* argument,
                                 MappedComputeHeap& result, bool capture) try
{
    using Cache = x2w_startup::ComputeRawHeapCache;
    constexpr UINT page_size = 1u << x2w::raw_heap_page_shift;
    constexpr UINT directory_words = x2w::raw_heap_directory_words;
    static_assert(D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1 - 1 <= x2w::raw_heap_physical_index_mask);
    constexpr UINT record_bytes = Cache::record_words * sizeof(UINT);
    constexpr u64 max_view_bytes = u64{4} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP;
    const UINT slots = pass.mesh_heap_slots;
    const UINT stride = pass.mesh_heap_increment;
    if (!slots || slots > x2w::raw_heap_slot_count || stride < record_bytes || stride > Cache::max_stride || stride % 4)
        return "a GPU-selected raw SRV needs a bounded title descriptor heap";
    const auto base = pass.title_view_heap.record(0, u64{slots} * stride);
    if (!base) return "the logical raw heap span is outside the title descriptor heap";

    using x2w_startup::RawHeapDiagnostic;
    const auto mode = x2w_startup::raw_heap_diagnostic();
    LARGE_INTEGER begin{}, prepared{}, resolved{};
    if (mode != RawHeapDiagnostic::none) QueryPerformanceCounter(&begin);
    x2w_startup::RawHeapSyncStats stats;
    const char* sync = "full";
    Cache::Snapshot snapshot;
    std::shared_ptr<Cache> source_heap;
    bool synced = false, watched = false, readable = true;
    RawAddressReads address_reads;
    {
        // Like the host heap pass in VIctory, prepare the immutable inputs
        // alongside other lists' recording. Binding and read windows below
        // still belong to this recording and use the current resources.
        ReleaseSRWLockExclusive(&draw_lock);
        struct Reacquire { ~Reacquire() { AcquireSRWLockExclusive(&draw_lock); } } reacquire;
        address_reads.coverage = resource_address_index().owner_coverage();
        if (mode != RawHeapDiagnostic::full) {
            if (const auto cache = pass.compute_raw_heap_cache.lock(); cache && cache->matches(base, slots, stride)) {
                try {
                    readable = cache->sync(snapshot, stats, watched);
                    synced = readable;
                    if (synced) source_heap = cache;
                } catch (const std::bad_alloc&) {
                    stats = {};
                }
            }
        }
        if (mode != RawHeapDiagnostic::none) QueryPerformanceCounter(&prepared);
    }
    if (!readable) return "the raw heap's title descriptors could not be read";
    // Every directory entry starts at the all-null page. Only pages containing usable SRVs are appended.
    std::vector<UINT> map(directory_words + page_size, 0);
    std::fill_n(map.begin(), directory_words, directory_words);
    std::vector<IndirectBufferView> physical;
    std::map<std::tuple<u64, u64, u64, bool>, UINT> physical_indices;
    std::unordered_set<ID3D12Resource*> retained;
    struct PendingRawView {
        UINT slot;
        IndirectBufferView view;
        const char* reason;
        x2w_startup::ComPtr<ID3D12Resource> mirror;
        std::shared_ptr<LeasedComputeRead> lease;
        std::optional<HRESULT> adopted;
    };
    std::vector<PendingRawView> pending;
    static InputBufferLookup::Placements saved_placements; // draw_lock
    InputBufferLookup resources(synced && !capture ? &saved_placements : nullptr);
    static RawComputeAddressSeeds saved_seeds; // draw_lock
    const bool cache_seeds = source_heap && !capture;
    if (cache_seeds && saved_seeds.heap.lock() != source_heap) {
        saved_seeds.slots.clear();
        saved_seeds.heap = source_heap;
    }
    UINT seed_hits = 0;
    UINT mapped = 0, unavailable = 0, refreshed = 0, rebased = 0;
    const UINT reserved = fixed + 2;  // null, fixed inputs and outputs, and the slot map itself
    const auto valid_view = [&](const IndirectBufferView& view) {
        const auto bias = view.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
        return view.resource && view.bytes >= min_bytes && bias % sizeof(UINT) == 0 &&
            view.bytes <= max_view_bytes - bias && !excluded.count(view.resource);
    };
    const auto adopt_copied = [&](const IndirectBufferView& view) {
        const auto* base = reinterpret_cast<void*>(view.snapshot_address - view.offset);
        return linear_buffers().adopt(device_of(self->own().list_device), view.resource, base,
            view.resource->GetDesc().Width, nullptr, view.offset, view.bytes);
    };
    const auto bind_view = [&](UINT slot, const UINT* words, IndirectBufferView view, const char* why,
                               const x2w_startup::ComPtr<ID3D12Resource>& mirror,
                               const std::shared_ptr<LeasedComputeRead>& lease,
                               std::optional<HRESULT> adopted = std::nullopt) -> const char* {
        const bool address_read = view.source == IndirectBufferView::address_compute_read;
        const auto bias = static_cast<UINT>(view.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
        const auto describe = [&](u64 status, UINT packed = 0) {
            if (!capture) return;
            try {
                result.snapshot.push_back({slot, status, packed, view.resource ? view.resource->GetGPUVirtualAddress() : 0,
                                           view.offset, view.bytes});
                if (status == 1) {
                    if (!why) why = "the view has no native backing";
                    auto& reasons = result.unresolved_reasons;
                    const auto reason = std::find(reasons.begin(), reasons.end(), why);
                    const UINT id = static_cast<UINT>(reason - reasons.begin()) + 1;
                    if (reason == reasons.end()) reasons.push_back(why);
                    result.unresolved.push_back({slot, id, words[0], words[1], words[2], words[3]});
                }
            } catch (const std::bad_alloc&) {
                capture = false;
                result.snapshot.clear();
                result.unresolved.clear();
                result.unresolved_reasons.clear();
                log("x2w-compute-snapshot heap view metadata allocation failed");
            }
        };
        if (!valid_view(view)) {
            const u64 status = !view.resource ? 1 : excluded.count(view.resource) ? 3 : 2;
            describe(status);
            ++unavailable;
            return nullptr;
        }
        const bool copied = IndirectBufferView::needs_refresh(view.source);
        if (copied) {
            if ((adopted ? *adopted : adopt_copied(view)) != S_OK) {
                describe(4);
                ++unavailable;
                return nullptr;
            }
            if (!schedule_preserved_gpu_buffer(self, view.resource))
                return "a GPU-selected raw view could not be scheduled for refresh";
            ++refreshed;
        }
        if (address_read) {
            auto& selected = pass_of(self).compute_address_reads;
            if (!selected.count(view.resource) && !retain_with_recording(self, mirror))
                return "the address-only compute SRV mirror could not be retained";
            const auto title = lease ? reinterpret_cast<u64>(lease->pin.data()) : view.snapshot_address - view.offset;
            x2w_startup::LinearBuffers::add_read_window(selected, view.resource, title,
                                                        {view.offset, view.offset + view.bytes}, lease);
            ++refreshed;
        } else if (!copied && retained.insert(view.resource).second &&
                   !retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(view.resource))) {
            return "a GPU-selected raw view could not be retained";
        }
        const UINT directory = slot >> x2w::raw_heap_page_shift;
        if (map[directory] == directory_words) {
            map[directory] = static_cast<UINT>(map.size());
            map.resize(map.size() + page_size, 0);
        }
        // Keep the same inclusive start in the shader and exclusive end in the SRV without copying the buffer.
        // Logical slots with the same physical view share one descriptor. Their packed biases are independent.
        const UINT64 physical_offset = view.offset - bias;
        const UINT64 physical_bytes = view.bytes + bias;
        const auto key = std::tuple{reinterpret_cast<u64>(view.resource), physical_offset, physical_bytes, view.upload};
        auto found = physical_indices.lower_bound(key);
        if (found == physical_indices.end() || found->first != key) {
            if (physical.size() >= D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1 - reserved)
                return "the GPU-selected raw views exceed the physical descriptor limit";
            found = physical_indices.emplace_hint(found, key, reserved + static_cast<UINT>(physical.size()));
            auto aligned_view = view;
            aligned_view.offset = physical_offset;
            aligned_view.bytes = physical_bytes;
            physical.push_back(aligned_view);
        }
        const UINT packed = found->second | (bias << x2w::raw_heap_physical_index_bits);
        describe(0, packed);
        ++mapped;
        rebased += bias != 0;
        map[map[directory] + (slot & (page_size - 1))] = packed;
        return nullptr;
    };
    const auto bind = [&](UINT slot, const UINT* words) -> const char* {
        ViewRecord token{};
        const bool content = cache_seeds && words[0] == view_token_magic && x2w_startup::is_view_content(words);
        if (content) {
            const auto found = saved_seeds.slots.find(slot);
            if (found != saved_seeds.slots.end() && found->second.matches(words, self->own().list_device)) {
                ++seed_hits;
                pending.push_back({slot, found->second.view, nullptr, {}, {}, {}});
                return nullptr;
            }
        }
        if (words[0] == view_token_magic) {
            if (!token_view(words, token) || token.slot != 18 || token.desc_bytes < ViewRecord::srv_desc_bytes)
                return nullptr;
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            std::memcpy(&desc, token.desc, ViewRecord::srv_desc_bytes);
            if (desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || !token.resource) return nullptr;
        }
        const char* reason = nullptr;
        auto view = indirect_table_buffer(self, words, false, capture ? &reason : nullptr, max_view_bytes,
            D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, false, true, nullptr, nullptr, nullptr,
            InputBufferUse::mapped_compute_heap, true, token.resource ? &token : nullptr, capture ? nullptr : &resources);
        if (!capture && IndirectBufferView::needs_refresh(view.source) && valid_view(view)) {
            pending.push_back({slot, view, reason, x2w_startup::ComPtr<ID3D12Resource>(view.resource), {}, {}});
            return nullptr;
        }
        if (view.source != IndirectBufferView::address_compute_read)
            return bind_view(slot, words, view, reason, {}, {});
        if (!capture) {
            constexpr std::size_t max_seeds = 128u << 10;
            if (content && saved_seeds.slots.size() < max_seeds) {
                const auto& owner = view.address_owner->own();
                RawComputeAddressSeed seed{{}, view, owner.title_memory, owner.real, owner.deferred_address_srv_device};
                std::copy_n(words, seed.words.size(), seed.words.begin());
                try { saved_seeds.slots.insert_or_assign(slot, std::move(seed)); }
                catch (const std::bad_alloc&) {} // Resolution already succeeded without the optional cache.
            }
            pending.push_back({slot, view, reason, {}, {}, {}});
            return nullptr;
        }
        x2w_startup::ComPtr<ID3D12Resource> mirror;
        std::shared_ptr<LeasedComputeRead> lease;
        if (const char* failure = address_reads.resolve(self->own().list_device, view, reason, mirror, lease)) return failure;
        view.resource = mirror.Get();
        return bind_view(slot, words, view, reason, mirror, lease);
    };
    if (synced) {
        sync = watched ? "write-watch" : "compare";
        for (const auto& chunk : snapshot)
            for (const auto& record : *chunk)
                if (record.kinds & Cache::raw_buffer)
                    if (const char* why = bind(record.slot, record.words.data())) return why;
    } else {
        Cache::ChunkBytes page;
        for (UINT start = 0; start < slots; start += Cache::chunk_slots) {
            const UINT entries = (std::min)(slots - start, Cache::chunk_slots);
            if (!copy_title_bytes(page.data(), reinterpret_cast<const void*>(base + u64{start} * stride), entries * stride))
                return "the raw heap's title descriptors could not be read";
            stats.scanned_slots += entries;
            for (UINT within = 0; within < entries; ++within) {
                const auto* words = page.data() + within * (stride / sizeof(UINT));
                if (!raw_heap_candidate(words)) continue;
                if (const char* why = bind(start + within, words)) return why;
            }
        }
    }
    LARGE_INTEGER read_begin{}, read_end{};
    if (!pending.empty()) {
        {
            // Collect buffer reads beside the other recording lists. Leases
            // pin their mapping and placed views already hold their resource.
            // The copy prelude and submission alias checks still follow.
            auto* device = self->own().list_device;
            ReleaseSRWLockExclusive(&draw_lock);
            struct Reacquire { ~Reacquire() { AcquireSRWLockExclusive(&draw_lock); } } reacquire;
            if (mode != RawHeapDiagnostic::none) QueryPerformanceCounter(&read_begin);
            address_reads.query_page_aliases(device, pending);
            address_reads.query_range_aliases(pending);
            std::map<std::tuple<u64, u64, u64, u64>, HRESULT> copied_ranges;
            for (auto& entry : pending) {
                if (IndirectBufferView::needs_refresh(entry.view.source)) {
                    const auto& view = entry.view;
                    const auto key = std::tuple{reinterpret_cast<u64>(view.resource), view.snapshot_address, view.offset, view.bytes};
                    const auto [cached, added] = copied_ranges.try_emplace(key, S_FALSE);
                    if (added) cached->second = adopt_copied(view);
                    entry.adopted = cached->second;
                } else {
                    if (const char* failure = address_reads.resolve(device, entry.view, entry.reason, entry.mirror, entry.lease))
                        return failure;
                    entry.view.resource = entry.mirror.Get();
                }
            }
            if (mode != RawHeapDiagnostic::none) QueryPerformanceCounter(&read_end);
        }
        for (const auto& entry : pending)
            if (const char* failure = bind_view(entry.slot, nullptr, entry.view, entry.reason, entry.mirror, entry.lease,
                                                entry.adopted))
                return failure;
    }
    if (mode != RawHeapDiagnostic::none) QueryPerformanceCounter(&resolved);
    ComputeRawSlotMap mapping{std::move(map)};
    result.map_bytes = mapping.bytes();
    // The generated indices can share immutable bytes even when each dispatch
    // owns a different heap. Keep these maps in the regular upload ring so
    // they cannot exhaust the guest-memory snapshot pool.
    auto* device = device_of(self->own().list_device);
    static x2w_startup::TextureSlotMapCache<ComputeRawSlotMap, UploadReservation> map_uploads; // draw_lock
    bool reused_map = false;
    result.slot_map = map_uploads.get(device, mapping, [&](const ComputeRawSlotMap& content) {
        auto slice = reserve_upload_ring(self, content.bytes());
        if (slice) std::memcpy(slice.mapped, content.words.data(), content.bytes());
        return slice;
    }, reused_map, [&](const UploadReservation& slice) {
        x2w_startup::ExclusiveNoteLock lock(allocator_lock);
        return hold_upload_reservation(slice, upload_chunks, 0, self->own().upload_chunks);
    });
    if (!result.slot_map)
        return "the GPU-selected raw slot map could not be allocated";

    LARGE_INTEGER state_begin{};
    std::vector<ID3D12Resource*> state_resources;
    std::unordered_set<ID3D12Resource*> seen;
    result.views.reserve(physical.size());
    for (const auto& view : physical) {
        result.views.push_back({view.resource, view.offset, view.bytes});
        if (view.resource == argument) result.reads_argument = true;
        if (!view.upload && seen.insert(view.resource).second) state_resources.push_back(view.resource);
    }
    // Subranges contribute separate descriptors but share one resource state.
    if (mode != RawHeapDiagnostic::none) QueryPerformanceCounter(&state_begin);
    for (auto* resource : state_resources)
        require_state(self, resource, compute_srv_state(resource, argument));
    if (mode != RawHeapDiagnostic::none) {
        LARGE_INTEGER end{}, frequency{};
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&frequency);
        log("x2w-draw raw heap sync: %s scanned=%u compared=%llu record-ns=%llu resolve-ns=%llu emit-ns=%llu "
            "prepare-ns=%llu address-proofs-ns=%llu address-pages=%zu address-page-hits=%u address-ranges=%u "
            "address-range-hits=%u address-alias-batches=%u address-batched-leases=%u layouts=%zu descriptors=%zu/%u placed=%zu placed-hits=%u "
            "state-resources=%zu state-ns=%llu map-bytes=%zu map-reused=%u cached-unreadable=%zu address-seeds=%u", sync,
            stats.scanned_slots, stats.compared_bytes, (end.QuadPart - begin.QuadPart) * 1000000000ull / frequency.QuadPart,
            (resolved.QuadPart - begin.QuadPart) * 1000000000ull / frequency.QuadPart,
            (end.QuadPart - resolved.QuadPart) * 1000000000ull / frequency.QuadPart,
            (prepared.QuadPart - begin.QuadPart) * 1000000000ull / frequency.QuadPart,
            (read_end.QuadPart - read_begin.QuadPart) * 1000000000ull / frequency.QuadPart,
            address_reads.pages.size(), address_reads.page_hits, address_reads.range_checks, address_reads.range_hits,
            address_reads.alias_batches, address_reads.batched_leases,
            resources.layouts.size(), physical.size(), mapped, resources.placements.ranges.size(), resources.placement_hits,
            state_resources.size(),
            (end.QuadPart - state_begin.QuadPart) * 1000000000ull / frequency.QuadPart,
            result.map_bytes, static_cast<unsigned>(reused_map), address_reads.refresh_probe.cached_refusals(), seed_hits);
    }
    static LONG logged;
    if (first_calls(logged, 8))
        log("x2w-draw GPU-selected raw heap: %u logical slots, %u mapped, %u unavailable, %zu map bytes, %u refreshed, %u rebased, %zu physical descriptors",
            slots, mapped, unavailable, result.map_bytes, refreshed, rebased, physical.size());
    return nullptr;
} catch (const std::bad_alloc&) {
    return "the GPU-selected raw heap's staging allocation failed";
}

bool record_compute_buffer_probe(Wrapper* self, ID3D12Resource* resource, u64 offset, UINT bytes,
                                 u64 key, LONG frame, UINT event, bool upload = false,
                                 x2w_startup::ComputeSnapshot snapshot = {})
{
    if (!resource || draw_dumps().full()) return false;
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset > desc.Width || bytes > desc.Width - offset)
        return false;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC readback_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                          {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    DrawDump dump{};
    dump.frame = frame;
    dump.count = event;
    dump.key = key;
    dump.compute_snapshot = snapshot;
    dump.source_gpu_address = resource->GetGPUVirtualAddress();
    dump.source_offset = offset;
    if (event == 28 || snapshot.dispatch) dump.trace_recording = compute_output_recording(self);
    if (FAILED(device_of(self->own().list_device)->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &readback_desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dump.buffer))))
        return false;
    auto* destination = dump.buffer.Get();
    auto* list = recording(self);
    if (!retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(resource)) ||
        !draw_dumps().record(list, std::move(dump))) return false;
    auto state = D3D12_RESOURCE_STATE_COMMON;
    auto& states = pass_of(self).states;
    if (const auto known = states.find(resource); known != states.end()) state = known->second;
    if (!upload) require_state(self, resource, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(destination, 0, resource, offset, bytes);
    if (!upload) require_state(self, resource, state);
    return true;
}

static const Wrapper* small_compute_snapshot_owner(const UINT* words, u64 address, std::size_t bytes)
{
    if (!bytes || bytes > x2w_startup::ComputeInputSnapshots::max_bytes || words[0] != view_token_magic) return nullptr;
    ViewRecord token{};
    if (!token_view(words, token) || token.slot != 18 || !token.resource) return nullptr;
    auto* owner = as_wrapper(reinterpret_cast<const void*>(token.resource));
    if (!owner || owner->own().kind != resource_kind || !owner->own().unplaced_srv_backing ||
        InterlockedCompareExchange(&owner->own().refs, 0, 0) <= 0) return nullptr;
    const auto base = reinterpret_cast<u64>(owner->own().title_memory);
    const auto* info = resource_info(owner);
    return info && base && address >= base && address - base < info->console.Width &&
        bytes <= info->console.Width - (address - base) ? owner : nullptr;
}

static x2w_startup::ComputeInputSnapshots::Result stage_small_compute_snapshot(Wrapper* self, Pass& pass,
                                                                             const Wrapper* owner, u64 address,
                                                                             std::size_t bytes)
{
    if (!pass.compute_input_snapshots) {
        try { pass.compute_input_snapshots = std::make_unique<x2w_startup::ComputeInputSnapshots>(); }
        catch (const std::bad_alloc&) {} // The recording can still use an uncached slice.
    }
    return x2w_startup::ComputeInputSnapshots::stage(pass.compute_input_snapshots.get(), owner, address, bytes,
        [](void* target, u64 source, std::size_t size) {
            return x2w_local::guarded_memcpy(target, reinterpret_cast<const void*>(source), size, false);
        }, [&](std::size_t size) {
            const auto slice = reserve_upload_ring(self, size);
            return slice ? slice : reserve_upload_ring(self, size, true);
        }, [&](const UploadReservation& slice) {
            x2w_startup::ExclusiveNoteLock lock(allocator_lock);
            return self->own().list_open &&
                (hold_upload_reservation(slice, upload_chunks, 0, self->own().upload_chunks) ||
                 hold_upload_reservation(slice, snapshot_chunks, snapshot_chunk_base, self->own().upload_chunks));
        });
}

void trace_indirect_argument_write(Wrapper* self, ID3D12Resource* resource, u64 offset, u64 bytes,
                                   u64 key, const char* origin)
{
    constexpr UINT argument_table_bytes = 32u << 10;
    if (!trace_compute_outputs() || !resource || resource->GetDesc().Width != argument_table_bytes ||
        !linear_buffers().has_preserved_compute_uav(resource)) return;
    static LONG samples;
    if (!first_calls(samples, 192)) return;
    const LONG frame = InterlockedCompareExchange(&frame_number, 0, 0);
    if (record_compute_buffer_probe(self, resource, 0, argument_table_bytes, key, frame, 28))
        log("x2w-cull-output sample frame=%ld key=%016llx recording=%lld resource=%p offset=%llu bytes=%llu origin=%s",
            frame, key, compute_output_recording(self), resource, offset, bytes, origin);
}

const char* record_translated_dispatch(Wrapper* self, const TranslatedDispatch& dispatch)
{
    auto* list = recording(self);
    Pass& pass = pass_of(self);
    const u64 key = pass.pipeline->own().compute_request_key;
    const auto [x, y, z] = dispatch.groups;
    const char* reason = nullptr;
    LONG* counter = &compute_dispatches_refused;
    struct View {
        ID3D12Resource* resource;
        u64 offset, bytes;
        bool transition, texture, described;
        union {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
        } desc;  // a described desktop texture or typed buffer view
        Wrapper* wrapper;
        std::uint32_t words[8];  // a buffer's descriptor words as it was bound from (a content token is 8), and its stride
        UINT stride;
        // An indexed atomic UAV: the {stride, count} root constants bound at parameter 2 + its UAV index.
        UINT atomic_stride = 0, atomic_count = 0;
        bool atomic = false;
        bool mixed_copied_output = false;
        bool rgb9e5_alias = false;
        DepthUavPlane depth_plane_output = DepthUavPlane::none;
        size_t depth_update = SIZE_MAX;
        DXGI_FORMAT title_format = DXGI_FORMAT_UNKNOWN;  // an input texture: the view's format as the title recorded it
        int input_source = 0;
        u64 snapshot_address = 0, input_entry = 0;
    };
    static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) >= ViewRecord::srv_desc_bytes);
    static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) >= ViewRecord::uav_desc_bytes);
    const auto type = list->GetType();
    AcquireSRWLockExclusive(&draw_lock);
    auto& census = compute_translations()[key];
    ComputeTranslation* tr = &census;
    tr->key = key;
    ++tr->dispatches;
    std::uint32_t words[8] = {};
    // A content token is 8 words (view_content_token.h); a view keeps them whole for token_view.
    static_assert(sizeof(View::words) == sizeof(words));
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) reason = "the list type has no Dispatch";
    else if (x > x2w_startup::max_dispatch_groups || y > x2w_startup::max_dispatch_groups || z > x2w_startup::max_dispatch_groups)
        reason = "a group count is over the limit";
    else if (pass.compute_root_wrapper != pass.pipeline->own().compute_request_root)
        reason = "the compute root set is not the one the pipeline was created with";
    else if (!ensure_draw_heap(self->own().list_device)) reason = "no descriptor heap on this device";
    else {
        ID3D12Device* const device = device_of(self->own().list_device);
        const bool was_attempted = tr->native_attempted;
        queue_native_compute(*tr, device);
        // A selected compute producer can be dispatched only once for a scene.
        // Wait for the prewarm worker so that first dispatch has its native pipeline.
        static const bool fixture_wait = x2w_local::env_on("X2W_TEST_NATIVE_COMPUTE_WAIT");
        if (selected_compute_prewarm(key) || (fixture_wait && !was_attempted)) {
            while (tr->native_in_progress)
                if (!SleepConditionVariableSRW(&compute_publication_changed, &draw_lock, INFINITE, 0)) break;
        }
        // This can release and reacquire draw_lock (see ensure_published_compute). The checks above stay valid
        // across it, and tr's state, slots and pipeline are read only below.
        ensure_published_compute(*tr, device);
        if (tr->state != 1) {
            // A manifest the runtime cannot bind is the dispatch side's work; an absent one is the translator's.
            reason = tr->unmodelled ? tr->unmodelled : "no translation";
            counter = tr->unmodelled ? &compute_dispatches_unmodelled : &compute_dispatches_untranslated;
        } else {
            try {
                reason = select_compute_uint_outputs(pass, device, type, tr);
            } catch (const std::bad_alloc&) {
                reason = "the compute UAV format variant could not be cached";
            }
        }
    }
    // A word no slot 37 or 39 call wrote since the compute root was set has no value to pass (it is not 0).
    for (std::size_t i = 0; !reason && i < tr->uds.size(); ++i)
        if (tr->uds[i].source == ComputeTranslation::root_constant && !pass.compute_constants.is_bound(tr->uds[i].a, tr->uds[i].b, 1))
            reason = "an entry value was not set since the compute root";
    const std::size_t inputs = reason ? 0 : tr->srvs.size(), count = reason ? 0 : inputs + tr->uavs.size();
    const auto alternate_nulls = incompatible_alternate_outputs(pass, *tr);
    const bool has_alternate_nulls = alternate_nulls[0] != UINT_MAX;
    std::vector<View> views(reason ? 0 : count + tr->heap_srvs);
    std::size_t refused_buffer_input = inputs;
    std::size_t refused_texture_input = inputs;
    std::size_t refused_texture_output = count;
    bool refused_texture_created = false;
    if (!reason && dispatch.signature && tr->heap_srvs)
        reason = "translated indirect Dispatch requires fixed descriptor tables";
    for (std::size_t i = 0; i < count && !reason; ++i) {
        const bool output = i >= inputs;
        const ComputeTranslation::Slot slot = output ? tr->uavs[i - inputs] : tr->srvs[i];
        if (output && (i - inputs == alternate_nulls[0] || i - inputs == alternate_nulls[1])) {
            views[i].texture = views[i].described = true;
            views[i].desc.uav = {DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
            continue;
        }
        if (dispatch.signature && slot.heap && !slot.root_heap_span) {
            reason = "translated indirect Dispatch requires fixed descriptor tables";
            break;
        }
        if (slot.root_heap_span && !pass.compute_constants.is_bound(slot.a, slot.b, 1)) {
            reason = "a heap slot root constant was not set since the compute root";
            break;
        }
        std::uint32_t index = slot.a < 0 || slot.b < 0 ? 0 : pass.compute_constants.word(slot.a, slot.b);
        std::memset(words, 0, sizeof(words));
        if (!output && slot.root) {
            IndirectBufferView view;
            if (slot.root_cbv_bytes) {
                const auto* params = pass.compute_root_wrapper ? root_info(pass.compute_root_wrapper) : nullptr;
                if (!params || slot.a < 0 || static_cast<std::size_t>(slot.a) >= params->size() ||
                    static_cast<std::size_t>(slot.a) >= pass.compute_root_cbvs.size() ||
                    (*params)[slot.a].type != D3D12_ROOT_PARAMETER_TYPE_CBV) {
                    reason = "a compute root input is not a constant buffer view parameter";
                } else if (const auto address = pass.compute_root_cbvs[slot.a]; !address) {
                    reason = "a compute root CBV was not set since the compute root";
                } else if (address % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) {
                    reason = "a compute root CBV address is not 256-byte aligned";
                } else {
                    words[0] = static_cast<UINT>(address);
                    words[1] = static_cast<UINT>(address >> 32);
                    words[2] = slot.root_cbv_bytes;
                    const auto backing = compute_cbv_backing(self, address, slot.root_cbv_bytes);
                    if (!backing.resource || backing.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT ||
                        (backing.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
                        (!backing.upload && backing.initial != D3D12_RESOURCE_STATE_COMMON) ||
                        !retain_with_recording(self, backing.resource))
                        reason = "a compute root CBV has no coherent backing for the shader read";
                    else
                        view = {backing.resource.Get(), backing.offset, slot.root_cbv_bytes, 0, backing.upload};
                }
            } else {
                view = compute_root_srv_buffer(self, pass, slot.a, words, &reason);
            }
            if (reason && !tr->first_refusal)
                log("x2w-draw compute %016llx first refused input %zu (root %d), address 0x%llx", key, i, slot.a,
                    u64{words[0]} | (u64{words[1]} << 32));
            views[i] = {view.resource, view.offset, view.bytes, !view.upload};
            views[i].stride = view.stride;
            views[i].input_source = view.source;
            std::memcpy(views[i].words, words, sizeof(views[i].words));
            continue;
        }
        if (output && slot.root) {
            IndirectBufferView view{};
            bool mixed_copied_output = false;
            reason = compute_root_uav_buffer(self, pass, slot.a, view, mixed_copied_output);
            for (const auto& ud : tr->uds)
                if (ud.source >= ComputeTranslation::output_word3 && ud.a == static_cast<int>(i - inputs) && !reason)
                    reason = "a compute root UAV has no original ISA descriptor words for entry constants";
            for (std::size_t input = 0; input < inputs && !reason; ++input)
                if (views[input].resource == view.resource) reason = "an output buffer is also an input";
            if (!reason && !retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(view.resource)))
                reason = "a compute root UAV's resource could not be retained with the recording";
            views[i] = {view.resource, view.offset, view.bytes, true};
            views[i].mixed_copied_output = mixed_copied_output;
            continue;
        }
        if (slot.word_param >= 0) {
            // The index word is read now from the recording's upload memory, where the title wrote it (no GPU command
            // writes there), at the dword-aligned 32-bit byte offset the program reads it at.
            const u64 table_entry = pass.compute_tables.table(slot.word_param).record(static_cast<u64>(slot.word_byte), 16);
            if (!table_entry || !x2w_local::readable(reinterpret_cast<const void*>(table_entry), 16)) {
                reason = "a table descriptor is not bound";
                break;
            }
            std::memcpy(words, reinterpret_cast<const void*>(table_entry), 16);
            const std::uint32_t at = slot.at + index * slot.times;
            const u64 address = words[0] | (u64{words[1] & 0xffff} << 32);
            const UINT stride = (words[1] >> 16) & 0x3fff;
            if (words[0] == view_token_magic || !list_upload_range(self, address + at, 4).resource) {
                reason = "a heap index word is not in the list's upload memory";
                break;
            }
            if (u64{at} + 4 > u64{stride ? stride : 1} * words[2]) {
                reason = "a heap index word is outside its table buffer";
                break;
            }
            std::memcpy(&index, reinterpret_cast<const void*>(address + at), 4);
        }
        // A heap record sits at the 32-bit byte offset the program computes, the index shifted left by 5, in the
        // title memory of the list's view heap: a literal byte offset, as a table's is.
        const u64 entry = slot.root_heap_span ? (index <= 0x07ffffffu && index < pass.mesh_heap_slots
                                             ? pass.title_view_heap.record(u64{index} * pass.mesh_heap_increment, 16) : 0)
            : slot.heap ? ((slot.word_param >= 0 || slot.a >= 0) && index < pass.title_view_heap_entries
                           ? pass.title_view_heap.record(std::uint32_t{index << 5}, 16) : 0)
            : slot.a < 0 || slot.b < 0 ? 0 : pass.compute_tables.table(slot.a).record(static_cast<u64>(slot.b), slot.texture ? 32 : 16);
        const std::size_t entry_bytes = slot.texture ? 32 : 16;
        if (!entry || !x2w_local::readable(reinterpret_cast<const void*>(entry), entry_bytes)) {
            reason = slot.heap ? "a heap record is outside the list's view heap" : "a table descriptor is not bound";
            break;
        }
        if (slot.texture) {
            std::memcpy(words, reinterpret_cast<const void*>(entry), entry_bytes);
        } else if (!read_buffer_words(entry, words)) {
            reason = "a content view token is not readable";
            break;
        }
        if (slot.texture) {
            // The title's descriptor memory carries the id of the view it created there. Nothing else is bound:
            // a null view would read zeros or drop the program's stores without a trace.
            ViewRecord record{};
            bool known = false, created = false;
            if (words[0] == view_token_magic) known = token_view(words, record, &created);
            else if ((!output || slot.typed_load) && !slot.heap) {
                UINT descriptor[8];
                if (read_title_heap_reference(pass, words, descriptor) && descriptor[0] == view_token_magic)
                    known = token_view(descriptor, record, &created);
            }
            Wrapper* const wrapper = known ? as_wrapper(reinterpret_cast<const void*>(record.resource)) : nullptr;
            ID3D12Resource* texture = !wrapper || wrapper->own().kind != resource_kind ? nullptr
                : output ? static_cast<ID3D12Resource*>(wrapper->own().real) : sampled_address_texture(wrapper);
            // Hold before the first use: the drain can free a retired texture that descriptors still name. An output
            // is the wrapper's own object; an input of a tiled address SRV is a separate texture outside the class.
            if (texture && (output || !wrapper->own().tiled_address_srv) && !retire_hold(self, wrapper)) texture = nullptr;
            const D3D12_RESOURCE_DESC resource = texture ? texture->GetDesc() : D3D12_RESOURCE_DESC{};
            if (!output) {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                const bool rgb9e5_alias = (record.flags & ViewRecord::rgb9e5_alias) != 0;
                UINT original[8]{};
                std::memcpy(original, words, sizeof(original));
                const bool described = record.desc_bytes >= ViewRecord::srv_desc_bytes;
                if (described) std::memcpy(&desc, record.desc, ViewRecord::srv_desc_bytes);
                const DXGI_FORMAT title_format = desc.Format ? desc.Format : resource.Format;
                if (desc.Format) desc.Format = desktop_format(desc.Format);
                words[3] = static_cast<std::uint32_t>(desc.Format ? desc.Format : resource.Format) | static_cast<std::uint32_t>(desc.ViewDimension) << 16;
                if (!known || record.slot != 18) reason = "an input texture entry is not the token of a shader resource view";
                else if (!texture || (resource.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
                    reason = "an input texture has no desktop texture to sample";
                else if (slot.srv_dimension != D3D12_SRV_DIMENSION_TEXTURE2D) {
                    // 1D, 2D array, 3D and cube: only the title's own described view of that dimension, inside its texture.
                    const bool one = slot.srv_dimension == D3D12_SRV_DIMENSION_TEXTURE1D;
                    const bool array = slot.srv_dimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    const bool cube = slot.srv_dimension == D3D12_SRV_DIMENSION_TEXTURECUBE;
                    if (!described)
                        reason = one ? "an input 1D texture has no recorded view description"
                            : array ? "an input 2D array texture has no recorded view description"
                            : cube ? "an input cube texture has no recorded view description"
                            : "an input 3D texture has no recorded view description";
                    else if (desc.ViewDimension != slot.srv_dimension)
                        reason = one ? "an input texture view is not 1D" : array ? "an input texture view is not 2D array"
                            : cube ? "an input texture view is not cube" : "an input texture view is not 3D";
                    else if (!x2w_startup::address_view_fits(resource, desc))
                        reason = "an input texture view does not fit its texture";
                    else if (x2w_startup::packed_target_format(desc.Format)) reason = "an input texture view has a packed format";
                    else if (cube) {
                        // The program declares a TextureCubeArray (manifest `texcubearr`), and a view must match the declared
                        // dimension: the title's cube becomes a one-cube array of the same mips and format. The fit check
                        // above ran on the title's view, which only a TEXTURECUBE of exactly six slices passes.
                        // The two views share a union: the mips are read before the rewrite, and First2DArrayFace takes the
                        // place of TextureCube.ResourceMinLODClamp, which the fit check already required to be 0.
                        const UINT most_detailed = desc.TextureCube.MostDetailedMip, levels = desc.TextureCube.MipLevels;
                        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
                        desc.TextureCubeArray.MostDetailedMip = most_detailed;
                        desc.TextureCubeArray.MipLevels = levels;
                        desc.TextureCubeArray.First2DArrayFace = 0;
                        desc.TextureCubeArray.NumCubes = 1;
                        desc.TextureCubeArray.ResourceMinLODClamp = 0.0f;
                    }
                }
                else if (described ? desc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D
                                   : resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || resource.DepthOrArraySize != 1)
                    reason = "an input texture view is not 2D";
                // shortcut: a packed format needs the stand-in rules of the draw path; add them with its first user.
                else if (x2w_startup::packed_target_format(desc.Format) && !rgb9e5_alias)
                    reason = "an input texture view has a packed format";
                views[i] = {texture, 0, 0, true, true, described};
                views[i].desc.srv = desc;
                views[i].wrapper = wrapper;
                views[i].rgb9e5_alias = rgb9e5_alias;
                if (reason) {
                    refused_texture_input = i;
                    views[i].input_entry = entry;
                    std::memcpy(views[i].words, original, sizeof(original));
                }
                views[i].title_format = title_format;
                continue;
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
            const bool described = record.desc_bytes >= ViewRecord::uav_desc_bytes;
            if (described) std::memcpy(&desc, record.desc, ViewRecord::uav_desc_bytes);
            if (desc.Format) desc.Format = desktop_format(desc.Format);
            const DXGI_FORMAT format = desc.Format ? desc.Format : resource.Format;
            const auto plane_output = known && record.slot == 19 && described && texture && !created &&
                !slot.typed_load && desc.ViewDimension == slot.uav_dimension
                    ? depth_plane_uav_candidate(wrapper, resource, desc, type) : DepthUavPlane::none;
            const bool depth_plane_output = plane_output != DepthUavPlane::none;
            // Both title planes become single-plane desktop color textures.
            if (depth_plane_output) {
                if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) desc.Texture2DArray.PlaneSlice = 0;
                else desc.Texture2D.PlaneSlice = 0;
            }
            words[3] = static_cast<std::uint32_t>(format) | static_cast<std::uint32_t>(desc.ViewDimension) << 16;
            if (!known || record.slot != 19) reason = "an output texture entry is not the token of an unordered access view";
            else if (slot.uav_dimension == D3D12_UAV_DIMENSION_TEXTURE3D &&
                     texture && (resource.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
                const auto& view = desc.Texture3D;
                if (!described || desc.ViewDimension != slot.uav_dimension || resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                    reason = "an output texture view or resource is not 3D";
                else {
                    // Slot 19 can retain a rejected range as an unmaterialized view.
                    reason = volume_uav_range_error(resource, view);
                    if (!reason && !created) reason = "an output texture view was not created on the desktop";
                }
            } else if (slot.uav_dimension == D3D12_UAV_DIMENSION_TEXTURE1D &&
                       texture && (resource.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
                // Checked before `created`, as for 3D: slot 19 records a 1D view with an out-of-range mip as refused.
                if (!described || desc.ViewDimension != slot.uav_dimension || resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                    reason = "an output texture view or resource is not 1D";
                else if (desc.Texture1D.MipSlice >= resource.MipLevels)
                    reason = "an output 1D texture mip is outside the resource";
                else if (!created)
                    reason = "an output texture view was not created on the desktop";
            } else if (!depth_plane_output &&
                       (!created || !texture || !(resource.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
                reason = "an output texture view was not created on the desktop";
            else if (slot.uav_dimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
                // The layer in HLSL is relative to FirstArraySlice: retain the caller's complete view.
                const auto& a = desc.Texture2DArray;
                if (!described || desc.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2DARRAY)
                    reason = "an output texture view is not a 2D array";
                else if (resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || resource.SampleDesc.Count != 1 ||
                         a.PlaneSlice || a.MipSlice >= resource.MipLevels || a.FirstArraySlice >= resource.DepthOrArraySize ||
                         !a.ArraySize || a.ArraySize > resource.DepthOrArraySize - a.FirstArraySlice)
                    reason = "an output texture array view is outside the resource";
            } else if (described ? desc.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || desc.Texture2D.PlaneSlice
                               : resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || resource.DepthOrArraySize != 1)
                reason = "an output texture view is not 2D";
            if (!reason && x2w_startup::packed_target_format(format)) reason = "an output texture view has a packed format";
            if (!reason && plane_output == DepthUavPlane::stencil && !slot.uint_texture_store)
                reason = "the R8 stencil plane requires an unsigned texture store";
            if (!reason && slot.atomic_uint_texture && format != DXGI_FORMAT_R32_UINT)
                reason = "an image atomic requires an R32_UINT UAV";
            if (!reason && slot.uint_texture_store && format != DXGI_FORMAT_R32_UINT && plane_output != DepthUavPlane::stencil) {
                if (!described || format != DXGI_FORMAT_R8_UINT || resource.Format != format ||
                    desc.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || resource.SampleDesc.Count != 1 ||
                    resource.DepthOrArraySize != 1 || desc.Texture2D.MipSlice >= resource.MipLevels)
                    reason = "an unsigned image store requires a matching R32_UINT or R8_UINT UAV";
                else {
                    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
                    if (FAILED(device_of(the_device)->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
                        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
                        reason = "an R8 image store requires typed UAV store support";
                }
            }
            if (!reason && slot.typed_load) {
                if (!described || desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || resource.Format != desc.Format ||
                    resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || resource.DepthOrArraySize != 1 ||
                    resource.SampleDesc.Count != 1 || desc.Texture2D.MipSlice >= resource.MipLevels) {
                    reason = "a typed image load and store requires a matching RGBA16_FLOAT 2D UAV";
                } else {
                    auto* device = device_of(the_device);
                    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
                    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
                    const bool additional = SUCCEEDED(device->CheckFeatureSupport(
                        D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) && options.TypedUAVLoadAdditionalFormats;
                    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
                        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
                        reason = "format has no typed UAV store on this device";
                    else
                        reason = typed_uav_load_refusal(format, support.Support2, additional);
                }
            }
            if (!reason && slot.channels < 4) {
                const auto storage = depth_plane_output ? format : resource.Format;
                if (float_output_channels(format) != slot.channels || float_output_channels(storage) != slot.channels)
                    reason = "an exact-width image store requires a matching output texture channel count";
                else {
                    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{storage};
                    if (FAILED(device_of(the_device)->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support,
                                                                         sizeof(support))) ||
                        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
                        reason = "an exact-width image store requires typed UAV store support";
                    desc.Format = storage;
                }
            }
            if (!reason && !slot.atomic_uint_texture && !slot.uint_texture_store && !float_output_channels(format))
                reason = "an output texture format is not a float or normalized one";
            // One state per resource here: a texture read and written by the same call is refused. Two outputs
            // of one texture (two mips) share the unordered access state.
            for (std::size_t input = 0; input < inputs && !reason && !depth_plane_output; ++input)
                if (views[input].wrapper == wrapper && !views[input].rgb9e5_alias)
                    reason = "an output texture is also an input of the dispatch";
            views[i] = {texture, 0, 0, true, true, described};
            views[i].desc.uav = desc;
            views[i].wrapper = wrapper;
            views[i].depth_plane_output = plane_output;
            if (reason) {
                refused_texture_output = i;
                refused_texture_created = created;
            }
            continue;
        }
        if (!output && slot.typed_bytes) {
            IndirectBufferView range{};
            D3D12_SHADER_RESOURCE_VIEW_DESC typed{};
            reason = typed_dword_input_view(self, words, slot.typed_bytes, range, typed);
            views[i] = {range.resource, range.offset, range.bytes, !range.upload, false, true};
            views[i].desc.srv = typed;
            views[i].stride = range.stride;
            views[i].input_source = range.source;
            views[i].snapshot_address = range.snapshot_address;
            std::memcpy(views[i].words, words, sizeof(views[i].words));
            continue;
        }
        if (!output) {
            // Each condition of a complete GPU-backed buffer range has its own reason.
            // Root-selected SRVs can name full GPU buffers. The resolver's independent
            // 16 MiB snapshot limit still applies to data copied from title memory.
            const u64 limit = slot.root_heap_span ? u64{4} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP : 16u << 20;
            auto view = indirect_table_buffer(self, words, false, &reason, limit, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, true,
                                              slot.requires_identity_dst_sel, nullptr, nullptr, nullptr, InputBufferUse::compute_heap, true);
            if (reason && slot.scalar_window && words[0] != view_token_magic &&
                !std::strcmp(reason, "an input is in title memory outside any placed buffer")) {
                const u64 address = words[0] | (u64{words[1] & 0xffff} << 32);
                const UINT stride = (words[1] >> 16) & 0x3fff;
                const u64 extent = u64{stride ? stride : 1} * words[2];
                const u64 bytes = extent;
                u64 start{};
                ID3D12Resource* chunk{};
                if (bytes >= slot.scalar_window && bytes <= 65536 && bytes % 4 == 0 &&
                    readable_window(address, bytes) >= bytes && frame_copy(self, address, bytes, &start, &chunk) && chunk) {
                    view = {chunk, start, bytes, stride, true, 2};
                    reason = nullptr;
                }
            }
            if (view.source == 1) InterlockedIncrement(&compute_inputs_gpu_copied);
            if (!reason && slot.root_heap_span && view.bytes < slot.root_heap_span)
                reason = "a root-selected heap buffer is smaller than the shader read";
            if (!reason && slot.root_heap_span && !IndirectBufferView::needs_refresh(view.source) &&
                view.resource && !view.upload &&
                !retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(view.resource)))
                reason = "a compute input buffer could not be retained with the recording";
            if (view.resource && !IndirectBufferView::needs_aligned_copy(view.source) &&
                view.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT)
                reason = "an input buffer range is not 16-byte aligned in its resource";
            if (reason && !tr->first_refusal)  // once per key: which input, and where its descriptor was read
                log("x2w-draw compute %016llx first refused input %zu (%s %d %d), descriptor at 0x%llx: %08x %08x %08x %08x (%s)",
                    key, i, slot.heap ? "heap" : "table", slot.a, slot.b, entry, words[0], words[1], words[2], words[3], reason);
            views[i] = {view.resource, view.offset, view.bytes, !view.upload};
            views[i].stride = view.stride;
            views[i].input_source = view.source;
            views[i].snapshot_address = view.snapshot_address;
            views[i].input_entry = entry;
            std::memcpy(views[i].words, words, sizeof(views[i].words));
            continue;
        }
        if (words[0] == view_token_magic) {
            ComputeTokenOutput token{};
            reason = compute_token_output(self, words, token, key, tr->mapped_raw_heap_bytes != 0);
#ifdef X2W_NATIVE_SHADERS
            if (!reason && slot.half_typed_bytes) {
                const auto kind = slot.packed_d16_x ? x2w::ComputeViewKind::packed_d16_x_uav : x2w::ComputeViewKind::half_buffer_uav;
                const x2w::ComputeViewBinding binding{kind, 0, 0, 0, slot.half_typed_bytes};
                token.view.Format = desktop_format(token.view.Format);
                if (!x2w::native_buffer_store_view(binding, token.view, token.backing.Width))
                    reason = "formatted D16 write has an incompatible typed buffer UAV";
            }
#endif
            if (!reason && slot.packed_d16_x && !slot.half_typed_bytes) {
                token.view.Format = desktop_format(token.view.Format);
                const x2w::ComputeViewBinding binding{x2w::ComputeViewKind::packed_d16_x_uav, 0, 0, 0, 2};
                if (!x2w::native_buffer_store_view(binding, token.view, token.backing.Width))
                    reason = "formatted D16 write has an incompatible typed buffer UAV";
            }
            if (!reason && slot.typed_bytes) {  // the native route's view contract for a typed store
                const x2w::ComputeViewBinding binding{x2w::ComputeViewKind::typed_buffer_uav, 0, 0, 0, slot.typed_bytes};
                token.view.Format = desktop_format(token.view.Format);
                if (!x2w::native_buffer_store_view(binding, token.view, token.backing.Width))
                    reason = "a typed output token is not a typed buffer UAV of the stored width";
                else if (!typed_buffer_store_supported(token.view.Format))
                    reason = "an output typed buffer format does not support typed UAV stores";
            }
            if ((reason || token.mixed_copied_output || key == copied_object_uav_key() || tr->mapped_raw_heap_bytes) &&
                token.placement == Placement::copied_buffer &&
                trace_copied_compute_output(key, token.guest_resource, token.guest_base, token.offset, token.bytes)) {
                log("x2w-compute-output-watch key=%016llx groups=%u,%u,%u indirect=%u owner=0x%llx gpuva=0x%llx result=%s",
                    key, x, y, z, dispatch.signature != nullptr, token.guest_resource, token.desktop_gpuva,
                    reason ? reason : "bound");
                for (const auto& ud : tr->uds)
                    if (ud.source == ComputeTranslation::root_constant)
                        log("x2w-compute-output-constant key=%016llx root=%d word=%d value=0x%08x", key, ud.a, ud.b,
                            pass.compute_constants.word(ud.a, ud.b));
            }
            for (const auto& ud : tr->uds)
                if (ud.source >= ComputeTranslation::output_word3 && ud.a == static_cast<int>(i - inputs) && !reason)
                    reason = "an output token has no original ISA descriptor words for entry constants";
            for (std::size_t input = 0; input < inputs && !reason; ++input) {
                const auto& view = views[input];
                if (view.resource != token.resource) continue;
                reason = "an output buffer is also an input";
                if (tr->mapped_raw_heap_bytes && !tr->first_refusal && trace_compute_outputs()) {
                    const auto& binding = tr->srvs[input];
                    log("x2w-compute-alias key=%016llx SRV=%d+%d range=%llu+%llu UAV=%d+%d range=%llu+%llu "
                        "indirect=%u same_argument_owner=%u argument_offset=%llu",
                        key, binding.a, binding.b, view.offset, view.bytes, slot.a, slot.b, token.offset, token.bytes,
                        dispatch.signature != nullptr, dispatch.argument == token.resource, dispatch.offset);
                }
            }
            if (!reason && !retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(token.resource)))
                reason = "an output token's backing could not be retained with the recording";
            // An indexed atomic UAV reads its {stride, count} from root constants at b(u + 1). The shared
            // store-view check derives them from the token's view and rewrites it to the raw R32 view the
            // atomic operates on; any other shape is refused by that check's name.
            x2w::IndexedAtomicView atomic_shape{};
            D3D12_UNORDERED_ACCESS_VIEW_DESC atomic_view{};
            if (!reason && slot.atomic) {
                const x2w::ComputeViewBinding binding{x2w::ComputeViewKind::indexed_atomic_uav, 0, 0, 0, 4};
                atomic_view = token.view;
                if (!x2w::native_buffer_store_view(binding, atomic_view, token.backing.Width, &atomic_shape))
                    reason = "an indexed atomic output view has an unsupported stride or range";
            }
            if (!tr->logged_token_output || (!reason && !tr->logged_bound_token_output) ||
                (reason && tr->mapped_raw_heap_bytes && !tr->first_refusal)) {
                tr->logged_token_output = true;
                if (!reason) tr->logged_bound_token_output = true;
                log("x2w-draw compute UAV %016llx table=%d+%d entry=0x%llx token=%u created=%u dim=%u fmt=%u "
                    "first=%llu elements=%u stride=%u flags=%u backing-dim=%u backing-bytes=%llu backing-flags=%u "
                    "placement=%u owner=0x%llx guest-base=0x%llx counter=0x%llx desc-bytes=%u offset=%llu bytes=%llu result=%s",
                    key, slot.a, slot.b, entry, words[1], token.created, token.view.ViewDimension, token.view.Format,
                    token.view.Buffer.FirstElement, token.view.Buffer.NumElements, token.view.Buffer.StructureByteStride,
                    token.view.Buffer.Flags, token.backing.Dimension, token.backing.Width, token.backing.Flags,
                    static_cast<unsigned>(token.placement), token.guest_resource, token.guest_base, token.counter,
                    token.description_bytes, token.offset, token.bytes, reason ? reason : "bound");
            }
            views[i] = {token.resource, token.offset, token.bytes, true};
            views[i].mixed_copied_output = token.mixed_copied_output;
            if (!reason && (slot.half_typed_bytes || slot.packed_d16_x || slot.typed_bytes)) {
                views[i].described = true;
                views[i].desc.uav = token.view;
            }
            if (!reason && slot.atomic) {
                views[i].described = true;
                views[i].desc.uav = atomic_view;
                views[i].atomic = true;
                views[i].atomic_stride = atomic_shape.stride;
                views[i].atomic_count = atomic_shape.count;
            }
            continue;
        }
        if (slot.atomic) {
            reason = "an indexed atomic output needs a slot-19 token view";
            break;
        }
        if (slot.half_typed_bytes) {
            reason = "formatted D16 write needs the original typed buffer view";
            break;
        }
        // Hardware descriptors address guest memory directly and must name a unique writable backing.
        const u64 address = words[0] | (u64{words[1] & 0xffff} << 32);
        const UINT stride = (words[1] >> 16) & 0x3fff;
        const unsigned half_bytes = slot.half_buffer_bytes;
        const unsigned typed_bytes = slot.typed_bytes;  // `uav <i> typed`: 4 bytes per stored component
        const unsigned element = half_bytes ? half_bytes : typed_bytes;
        const bool packed = slot.packed_d16_x && !slot.half_typed_bytes;
        const unsigned alignment = element ? element : (packed ? 2u : D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
        const u64 bytes = u64{stride ? stride : 1} * words[2];
        const bool sized = words[0] != view_token_magic && bytes && (element || packed || bytes % 4 == 0) && bytes <= (16u << 20);
        const auto placed = sized ? placed_buffer_range(self->own().list_device, address, bytes) : PlacedVertexView{};
        const ResourceInfo* info = placed.owner ? resource_info(placed.owner) : nullptr;
        auto* resource = placed.owner ? static_cast<ID3D12Resource*>(placed.owner->own().real) : nullptr;
        const u64 offset = placed.owner ? address - reinterpret_cast<u64>(placed.owner->own().title_memory) : 0;
        UINT channels = 0;
        const char* typed_refusal = typed_bytes ? typed_dword_descriptor(words, typed_bytes / 4, true, channels) : nullptr;
        if (words[0] == view_token_magic) reason = "an output buffer descriptor is a view token";
        else if (half_bytes && !half_buffer_descriptor_matches(words, half_bytes))
            reason = "a half buffer store requires matching format, stride and structured bounds";
        else if (typed_refusal) reason = typed_refusal;
        else if (typed_bytes && channels * 4 != typed_bytes)
            reason = "a typed output FORMAT has another width than the stored components";
        else if (!bytes) reason = "an output buffer descriptor has zero records";
        else if (!sized) reason = half_bytes ? "an output half buffer range is over 16 MiB"
                                : typed_bytes ? "an output typed buffer range is over 16 MiB"
                                : packed ? "an output packed D16 buffer range is over 16 MiB"
                                         : "an output buffer range is over 16 MiB or not whole dwords";
        else if (placed.reject) reason = "an output range crosses the end of a placed buffer";
        else if (!placed.owner) reason = "an output is in title memory outside any placed buffer";
        else if (!resource || (!placed.alias && (!mesh86_material_refresh_on() || half_bytes || packed)))
            reason = "an output is in a placed buffer that does not alias title memory";
        else if (!info || info->initial_state != D3D12_RESOURCE_STATE_COMMON)
            reason = "an output buffer's resource was not created in the common state";
        else if (offset % alignment) reason = half_bytes ? "an output half buffer is not element-aligned in its resource"
                                            : typed_bytes ? "an output typed buffer is not element-aligned in its resource"
                                            : packed ? "an output packed D16 buffer is not element-aligned in its resource"
                                                     : "an output buffer range is not 16-byte aligned in its resource";
        else if (!(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            reason = "an output buffer has no unordered access";
        for (std::size_t input = 0; input < inputs && !reason; ++input)
            if (views[input].resource == resource) reason = "an output buffer is also an input";
        D3D12_UNORDERED_ACCESS_VIEW_DESC packed_desc{};
        if (!reason && packed)
            reason = packed_d16_x_view_refusal(words, offset, resource->GetDesc().Width, packed_desc);
        if (!reason && !placed.alias && !prepare_copied_compute_uav(self, placed.owner, resource, resource->GetDesc().Width))
            reason = "an output UAV has no coherent copied buffer";
        if (reason && !tr->first_refusal)
            log("x2w-draw compute raw UAV %016llx table=%d+%d entry=0x%llx words=%08x/%08x/%08x/%08x "
                "stride=%u bytes=%llu result=%s", key, slot.a, slot.b, entry, words[0], words[1], words[2], words[3],
                stride, bytes, reason);
        views[i] = {resource, offset, bytes, true};
        views[i].mixed_copied_output = !reason && !placed.alias;
        if (!reason && element) {
            const auto format = half_bytes ? x2w::native_half_buffer_format(half_bytes)
                                           : x2w_startup::typed_dword_uint_format(channels);
            if (!typed_buffer_store_supported(format)) {
                reason = half_bytes ? "an output half buffer format does not support typed UAV stores"
                                    : "an output typed buffer format does not support typed UAV stores";
            } else {
                views[i].described = true;
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = format;
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = offset / element;
                desc.Buffer.NumElements = words[2];
                views[i].desc.uav = desc;
            }
        }
        if (!reason && packed) {
            if (!typed_buffer_store_supported(packed_desc.Format)) {
                reason = "an output packed D16 buffer format does not support typed UAV stores";
            } else {
                views[i].described = true;
                views[i].desc.uav = packed_desc;
            }
        }
        std::memcpy(views[i].words, words, sizeof(views[i].words));
    }
    for (UINT r = 0; r < tr->heap_srvs && !reason; ++r) {
        std::memset(words, 0, sizeof(words));
        const u64 entry = r < pass.title_view_heap_entries ? pass.title_view_heap.record(u64{r} << 5, 16) : 0;
        if (!entry || !x2w_local::readable(reinterpret_cast<const void*>(entry), 16)) {
            reason = "a heap record is outside the list's view heap";
            break;
        }
        if (!read_buffer_words(entry, words)) {
            reason = "a content view token is not readable";
            break;
        }
        auto view = indirect_table_buffer(self, words, false, &reason, 16u << 20, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, false,
                                          false, nullptr, nullptr, nullptr, InputBufferUse::ordinary, true);
        if (reason && !tr->first_refusal)
            log("x2w-draw compute %016llx first refused heap record %u, descriptor at 0x%llx", key, r, entry);
        for (std::size_t output = inputs; output < count && !reason; ++output)
            if (views[output].resource == view.resource) reason = "an output buffer is also an input";
        if (!reason && view.source == IndirectBufferView::aligned_gpu_copy) {
            const auto copy = stage_aligned_buffer_view(self, view.resource, view.offset, view.bytes);
            if (!copy.resource) reason = "aligned compute heap buffer copy could not be staged";
            view.resource = copy.resource;
            view.offset = copy.offset;
            view.upload = false;
        }
        views[count + r] = {view.resource, view.offset, view.bytes, !view.upload};
        views[count + r].stride = view.stride;
        std::memcpy(views[count + r].words, words, sizeof(views[count + r].words));
    }
    if (dispatch.argument)
        for (std::size_t i = inputs; i < count && !reason; ++i)
            if (views[i].resource == dispatch.argument) reason = "the indirect argument buffer is also a bound UAV";
    // The private upload buffers cannot be a title UAV or indirect argument. Its snapshots and null
    // inputs can wait until the output checks (including aliases with heap SRVs) have passed.
    for (std::size_t i = 0; i < inputs && !reason; ++i) {
        auto& view = views[i];
        const auto& slot = tr->srvs[i];
        if (IndirectBufferView::needs_refresh(view.input_source) && !schedule_preserved_gpu_buffer(self, view.resource)) {
            reason = "a compute input could not be scheduled for refresh";
        } else if (IndirectBufferView::needs_aligned_copy(view.input_source)) {
            const auto copy = stage_aligned_buffer_view(self, view.resource, view.offset, view.bytes);
            if (!copy.resource) reason = "aligned compute input copy could not be staged";
            view.resource = copy.resource;
            view.offset = copy.offset;
            view.transition = true;
        } else if (!view.resource && view.input_source == 2) {
            const auto bytes = static_cast<std::size_t>(view.bytes);
            const auto* owner = view.described ? nullptr : small_compute_snapshot_owner(view.words, view.snapshot_address, bytes);
            if (owner) {
                using Snapshots = x2w_startup::ComputeInputSnapshots;
                const auto captured = stage_small_compute_snapshot(self, pass, owner, view.snapshot_address, bytes);
                if (captured.status == Snapshots::unreadable)
                    reason = "a small compute input snapshot could not read title memory";
                else if (captured.status == Snapshots::unavailable)
                    reason = "a small compute input snapshot could not reserve upload or snapshot pool space";
                else {
                    view.resource = captured.slice.resource;
                    view.offset = captured.slice.offset;
                    static LONG snapshots;
                    static std::array<LONG, std::tuple_size_v<ProbeKeys>> selected_snapshots{};
                    const auto& keys = compute_trace_keys();
                    const auto selected = std::find(keys.begin(), keys.end(), key);
                    const bool traced = key && selected != keys.end()
                        ? first_calls(selected_snapshots[selected - keys.begin()], 16)
                        : trace_compute_outputs() && first_calls(snapshots, 32);
                    if (traced)
                        log("x2w-draw compute fixed snapshot key=%016llx owner=%p title=0x%llx bytes=%zu reused=%u",
                            key, owner, view.snapshot_address, bytes, captured.status == Snapshots::reused ? 1u : 0u);
                }
            } else if (readable_window(view.snapshot_address, bytes) < bytes) {
                reason = "an input range in title memory is not readable";
            } else {
                const auto slice = reserve_upload_ring(self, bytes, true);
                if (!slice) reason = "a compute input snapshot could not reserve snapshot pool space";
                else if (!x2w_local::guarded_memcpy(slice.mapped, reinterpret_cast<const void*>(view.snapshot_address), bytes, false))
                    reason = "a compute input snapshot could not read title memory";
                else {
                    view.resource = slice.resource;
                    view.offset = slice.offset;
                }
            }
        } else if (!view.resource && view.input_source == 3) {
            auto* zeros = reserve_upload_ring(self, 16, &view.offset, &view.resource, true);
            if (!zeros || !view.resource) reason = "a null input could not get its zero bytes";
            else std::memset(zeros, 0, 16);
        } else if (!view.input_source) {
            continue;
        }
        if (!reason && view.described && (view.input_source == 2 || view.input_source == 3 ||
                                          view.input_source == IndirectBufferView::aligned_gpu_copy)) {
            // The descriptor's size was checked earlier. Its element offset depends on the actual pool slice.
            const UINT element = x2w_startup::typed_buffer_format_bytes(view.desc.srv.Format);
            // GPU slices align to a whole element, including 12-byte formats.
            // The upload pool uses a different alignment, so check both.
            if (view.offset % element) reason = "a typed input range does not start at a whole element";
            else view.desc.srv.Buffer.FirstElement = view.offset / element;
        } else if (!reason && !view.described && view.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) {
            reason = "an input buffer range is not 16-byte aligned in its resource";
        }
        if (reason) {
            refused_buffer_input = i;
            std::memcpy(words, view.words, sizeof(words));
            if (!view.described && !tr->first_refusal)
                log("x2w-draw compute %016llx first refused input %zu (%s %d %d), descriptor at 0x%llx", key, i,
                    slot.heap ? "heap" : "table", slot.a, slot.b, view.input_entry);
        } else if (!view.described && !tr->input_path_logged) {
            tr->input_path_logged = true;
            const char* source = view.input_source == 1 ? "a GPU copy this list made"
                               : view.input_source == 3 ? "zeros for a null descriptor"
                               : view.input_source == IndirectBufferView::aligned_gpu_copy ? "an aligned GPU buffer copy"
                               : IndirectBufferView::needs_refresh(view.input_source)
                                   ? "a submit-time refresh of title memory" : "a snapshot of title memory";
            log("x2w-draw compute %016llx input %zu (%s %d %d) comes from %s (%llu bytes)", key, i,
                slot.heap ? "heap" : "table", slot.a, slot.b, source, view.bytes);
        }
    }
    // An entry value from a descriptor comes from the words its view was bound from in the loop above.
    std::uint32_t values[32] = {};
    for (std::size_t i = 0; !reason && i < tr->uds.size(); ++i) {
        const ComputeTranslation::Slot& ud = tr->uds[i];
        const View& view = views[ud.source >= ComputeTranslation::output_word3 ? inputs + ud.a : ud.a];
        std::uint32_t format = 0, word[8];
        switch (ud.source) {
        case ComputeTranslation::root_constant: values[i] = pass.compute_constants.word(ud.a, ud.b); break;
        case ComputeTranslation::input_stride: values[i] = view.stride; break;
        case ComputeTranslation::input_word3:
            std::memcpy(word, view.words, sizeof(word));
            if (formatted_buffer_word3(word, format)) {
                reason = "a formatted input has no word 3 the program decodes";
                std::memcpy(words, view.words, sizeof(view.words));
            }
            values[i] = word[3];
            break;
        case ComputeTranslation::input_image_width:
        case ComputeTranslation::input_image_base: {
            // The descriptor holds the image extent of mip 0 in texels and the view's first mip (AMD PAL, public).
            // 96-bit and block-compressed formats program another extent, and a padded view cannot be seen here.
            const auto fmt = static_cast<UINT>(view.title_format);
            if (!view.texture || !view.resource || tr->srvs[ud.a].srv_dimension != D3D12_SRV_DIMENSION_TEXTURE2D)
                reason = "an image field source is not an input texture";
            else if ((fmt >= 5 && fmt <= 8) || (fmt >= 70 && fmt <= 84) || (fmt >= 94 && fmt <= 99))
                reason = "an image field source has a format whose descriptor extent is not its width";
            else if (ud.source == ComputeTranslation::input_image_width)
                values[i] = static_cast<std::uint32_t>(view.resource->GetDesc().Width - 1);
            else
                values[i] = view.described ? view.desc.srv.Texture2D.MostDetailedMip : 0;
            break;
        }
        case ComputeTranslation::output_word3: values[i] = view.words[3]; break;
        case ComputeTranslation::output_stride: values[i] = view.words[1] >> 16; break;  // unmasked: the program checks the swizzle bits
        case ComputeTranslation::output_records: values[i] = view.words[2]; break;
        default: reason = "an entry value source is unknown"; break;
        }
    }
    // A texture the title filled in memory is brought up to date first. An upload recorded before a later one
    // fails only syncs content, as a draw sampling that texture would.
    for (std::size_t i = 0; i < inputs && !reason; ++i) {
        auto& view = views[i];
        if (!view.texture) continue;
        if (view.rgb9e5_alias) {
            view.resource = record_rgb9e5_alias(self, view.wrapper);
            if (!view.resource) reason = "an RGB9E5 alias input could not be copied";
        } else if (!upload_texture(self, view.wrapper, view.resource)) {
            reason = "an input texture could not be uploaded";
            std::memset(words, 0, sizeof(words));
        }
    }
    // A program that reads the directly indexed sampler heap (#3076) runs with the sampler heap the title set on the
    // list, entry n at title byte 16 * n. Each refusal here comes before the view descriptors are taken. The heap is the
    // draw path's snapshot (an unreadable entry or an unresolvable token is its border sampler, counted in the
    // "x2w-draw sampler heap" line); entry 2047 is never read by the program, so a snapshot with or without the reserved
    // fallback serves, and the list's existing one is kept to avoid rebuilding the heap between draws and dispatches.
    if (!reason && tr->sampler_heap_bytes) {
        if (!pass.title_samplers.address && !pass.sampler_heap_wrapper)
            reason = "no sampler heap is set on the list";
        else if (!prepare_draw_sampler_heap(self, pass, list, pass.sampler_snapshot ? pass.sampler_snapshot->reserved_fallback : true))
            reason = "the sampler heap could not be created";
        else if (!pass.sampler_snapshot->count)  // a wrapper without a readable shadow heap gives no entries
            reason = "the sampler heap has no readable entries";
        else if (u64{pass.sampler_snapshot->count} * x2w_startup::title_sampler_stride < tr->sampler_heap_bytes)
            reason = "the sampler heap is smaller than the program reads";
    }
    const UINT n = static_cast<UINT>(count + tr->heap_srvs);
    MappedComputeHeap mapped_heap;
    const auto heap_view = [&](std::size_t index) {
        const auto& view = views[index];
        ComputeHeapView descriptor{view.resource, view.offset, view.bytes};
        if (index < inputs || index >= count) {
            if (index < inputs && view.described) {
                descriptor.kind = ComputeHeapViewKind::srv;
                std::memcpy(descriptor.description.data(), &view.desc.srv, sizeof(view.desc.srv));
            } else if (index < inputs && view.texture) {
                descriptor.kind = ComputeHeapViewKind::default_srv;
            }
        } else if (view.described) {
            descriptor.kind = ComputeHeapViewKind::uav;
            std::memcpy(descriptor.description.data(), &view.desc.uav, sizeof(view.desc.uav));
        } else {
            descriptor.kind = view.texture ? ComputeHeapViewKind::default_uav : ComputeHeapViewKind::raw_uav;
        }
        return descriptor;
    };
    static UINT captured_dispatches; // draw_lock
    const bool snapshot_requested = dispatch.signature && key && key == compute_snapshot_key() && captured_dispatches < 4;
    if (!reason && tr->mapped_raw_heap_bytes) {
        std::unordered_set<ID3D12Resource*> excluded;
        for (std::size_t i = inputs; i < count; ++i) excluded.insert(views[i].resource);
        reason = map_compute_raw_heap(self, pass, tr->mapped_raw_heap_bytes, n, excluded, dispatch.argument,
                                      mapped_heap, snapshot_requested);
    }
    for (std::size_t i = inputs; i < count && !reason; ++i)
        if (views[i].mixed_copied_output && !schedule_preserved_gpu_buffer(self, views[i].resource))
            reason = "the copied compute output could not be scheduled for refresh";
    if (!reason) {
        try {
            auto& updates = pass.depth_plane_updates;
            for (std::size_t i = inputs; i < count; ++i) {
                auto& view = views[i];
                if (view.depth_plane_output == DepthUavPlane::none) continue;
                const auto recorded = std::find_if(updates.begin(), updates.end(), [&](const auto& update) {
                    return update.depth == view.resource && update.plane == view.depth_plane_output;
                });
                if (recorded != updates.end()) {
                    view.depth_update = static_cast<size_t>(recorded - updates.begin());
                } else {
                    DepthPlaneUpdate update;
                    const bool stencil = view.depth_plane_output == DepthUavPlane::stencil;
                    if (!(stencil ? prepare_stencil_plane_update(self, view.resource, update) :
                                    prepare_depth_plane_update(self, view.resource, update))) {
                        reason = stencil ? "the R8 stencil-plane UAV twin could not be prepared" :
                                           "the R16 depth-plane UAV twin could not be prepared";
                        break;
                    }
                    view.depth_update = updates.size();
                    updates.push_back(std::move(update));
                }
                view.resource = updates[view.depth_update].twin.Get();
            }
        } catch (const std::bad_alloc&) {
            reason = "the depth-stencil plane UAV writeback could not be retained";
        }
    }
    if (!reason && mapped_heap.slot_map) {
        try {
            std::vector<ComputeHeapView> fixed;
            fixed.reserve(n);
            for (std::size_t index = 0; index < n; ++index) fixed.push_back(heap_view(index));
            reason = finish_compute_raw_heap(self, pass, mapped_heap, std::move(fixed));
        } catch (const std::bad_alloc&) {
            reason = "the physical raw descriptor heap's staging allocation failed";
        }
    }
    if (reason) {
        if (!census.first_refusal) {
            census.first_refusal = reason;
            std::memcpy(census.refusal_words, words, sizeof(census.refusal_words));
        }
        static std::array<LONG, std::tuple_size_v<ProbeKeys>> traced_refusals{};
        const auto& keys = compute_trace_keys();
        const auto selected = keys.front() ? std::find(keys.begin(), keys.end(), key) : keys.end();
        if (key && selected != keys.end() && tr->state == 1 && first_calls(traced_refusals[selected - keys.begin()], 6)) {
            log("x2w-scene compute %016llx frame=%ld refused after PSO: %s words=%08x,%08x,%08x,%08x",
                key, InterlockedCompareExchange(&frame_number, 0, 0), reason, words[0], words[1], words[2], words[3]);
            if (refused_buffer_input < inputs) {
                const auto& view = views[refused_buffer_input];
                const auto& slot = tr->srvs[refused_buffer_input];
                log("x2w-scene compute %016llx refused t%zu root=%d table_offset=%d source=%u "
                    "title=0x%llx bytes=%llu entry=0x%llx table_tail=%08x,%08x,%08x,%08x",
                    key, refused_buffer_input, slot.a, slot.b, static_cast<unsigned>(view.input_source),
                    view.snapshot_address, view.bytes, view.input_entry,
                    view.words[4], view.words[5], view.words[6], view.words[7]);
            }
            if (refused_texture_input < inputs) {
                const auto& view = views[refused_texture_input];
                const auto& slot = tr->srvs[refused_texture_input];
                log("x2w-scene compute %016llx refused t%zu root=%d table_offset=%d texture=%p "
                    "expected_dim=%u view_dim=%u view_format=%u recording=%lld gpu_handle=0x%llx entry=0x%llx "
                    "root_cpu=0x%llx shader_heap=0x%llx source_heap=0x%llx heap_start=0x%llx heap_slots=%u stride=%u "
                    "table_words=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x",
                    key, refused_texture_input, slot.a, slot.b, view.resource, static_cast<UINT>(slot.srv_dimension),
                    static_cast<UINT>(view.desc.srv.ViewDimension), static_cast<UINT>(view.desc.srv.Format),
                    compute_output_recording(self), pass.compute_tables.gpu_handle(slot.a), view.input_entry,
                    pass.compute_tables.table(slot.a).address, pass.compute_tables.view_heap(), pass.source_view_heap,
                    pass.title_view_heap.address, pass.mesh_heap_slots, pass.mesh_heap_increment,
                    view.words[0], view.words[1], view.words[2], view.words[3], view.words[4], view.words[5],
                    view.words[6], view.words[7]);
            }
            if (refused_texture_output < count) {
                const auto index = refused_texture_output - inputs;
                const auto& view = views[refused_texture_output];
                const auto& slot = tr->uavs[index];
                const auto desc = view.resource ? view.resource->GetDesc() : D3D12_RESOURCE_DESC{};
                const auto* info = view.wrapper ? resource_info(view.wrapper) : nullptr;
                log("x2w-scene compute %016llx refused u%zu root=%d table_offset=%d target=%p "
                    "console_format=%u format=%u view=%u flags=0x%x size=%llux%u created=%u",
                    key, index, slot.a, slot.b, view.resource, info ? static_cast<unsigned>(info->console.Format) : 0u,
                    static_cast<unsigned>(desc.Format), static_cast<unsigned>(view.desc.uav.Format),
                    static_cast<unsigned>(desc.Flags), desc.Width, desc.Height, static_cast<unsigned>(refused_texture_created));
            }
        }
        const auto& refused_probe = compute_refused_input_probe();
        const auto binding = refused_probe[1];
        if (key && key == refused_probe[0] && binding && binding <= inputs && refused_texture_output < count) {
            static UINT saved;
            const auto& input = views[binding - 1];
            if (saved < 4 && input.resource && !input.texture && input.bytes >= 32 &&
                record_compute_buffer_probe(self, input.resource, input.offset, 32, key,
                    InterlockedCompareExchange(&frame_number, 0, 0), 0, !input.transition,
                    {saved + 1, x2w_startup::ComputeSnapshot::Part::input, static_cast<UINT>(binding - 1)})) {
                ++saved;
            }
        }
        ReleaseSRWLockExclusive(&draw_lock);
        InterlockedIncrement(counter);
        // Dispatches that arrive before the offline translation must not use up the lines for bind refusals.
        static LONG untranslated, refusals;
        if (!dispatch.signature && first_calls(counter == &compute_dispatches_refused ? refusals : untranslated, 16))
            log("x2w-draw compute %016llx Dispatch(%u, %u, %u) refused: %s", key, x, y, z, reason);
        return reason;
    }
    for (std::size_t i = inputs; i < count; ++i) {
        const auto& view = views[i];
        if (view.depth_plane_output == DepthUavPlane::stencil)
            copy_stencil_view(self, pass.depth_plane_updates[view.depth_update], view.desc.uav, StencilCopyDirection::to_twin);
    }
    ID3D12DescriptorHeap* const heap = mapped_heap.descriptors ? mapped_heap.descriptors.Get() : draw_heap;
    const UINT capture = snapshot_requested ? ++captured_dispatches : 0;
    using SnapshotPart = x2w_startup::ComputeSnapshot::Part;
    const auto snapshot = [&](SnapshotPart part, UINT slot, ID3D12Resource* resource, u64 offset, u64 bytes, bool upload) {
        if (!resource || !bytes) return;
        static const bool full_input = x2w_local::env_on("X2W_COMPUTE_SNAPSHOT_FULL_INPUT");
        // The indirect argument's owner can also be a large input SRV. Capture
        // that view at most twice so its relative reads can be replayed offline.
        const bool capture_arena = full_input && part == SnapshotPart::input && resource == dispatch.argument &&
            (capture == 1 || capture == 3);
        const u64 max_bytes = capture_arena ? 192u << 20 : 8u << 20;
        const auto length = static_cast<UINT>((std::min)(bytes, max_bytes));
        const auto frame = InterlockedCompareExchange(&frame_number, 0, 0);
        if (!record_compute_buffer_probe(self, resource, offset, length, key, frame, 0, upload, {capture, part, slot}))
            log("x2w-compute-snapshot capture=%u part=%u slot=%u could not record copy", capture, static_cast<unsigned>(part), slot);
        else if (length != bytes)
            log("x2w-compute-snapshot capture=%u part=%u slot=%u copied prefix %u/%llu bytes",
                capture, static_cast<unsigned>(part), slot, length, bytes);
    };
    UINT first = 1;
    if (!mapped_heap.descriptors) {
        first = static_cast<UINT>(InterlockedExchangeAdd(&draw_heap_cursor, static_cast<LONG>(n))) % draw_heap_size;
        if (first + n > draw_heap_size) {
            first = 0;
            InterlockedExchange(&draw_heap_cursor, static_cast<LONG>(n));
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dest{heap->GetCPUDescriptorHandleForHeapStart().ptr + std::size_t{first} * draw_heap_increment};
    for (std::size_t i = 0; i < n; ++i, dest.ptr += draw_heap_increment) {
        const View& view = views[i];
        if (i < inputs && view.texture) {
            // A compute list accepts no pixel-shader or depth state in a transition.
            require_state(self, view.resource, type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                : sampled_state(self, view.resource) | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (view.wrapper && !view.wrapper->own().tiled_address_srv) retire_hold(self, view.wrapper);
        } else if (i < inputs || i >= count) {
            if (view.transition) {
                auto state = compute_srv_state(view.resource, dispatch.argument);
                if (i < inputs && tr->srvs[i].root_cbv_bytes) state |= D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
                require_state(self, view.resource, state);
            }
        } else {
            require_state(self, view.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (!mapped_heap.descriptors) write_compute_heap_view(device_of(the_device), dest, heap_view(i));
    }
    if (capture) {
        snapshot(SnapshotPart::argument, 0, dispatch.argument, dispatch.offset, sizeof(D3D12_DISPATCH_ARGUMENTS), false);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& view = views[i];
            if (view.texture) continue;
            if (i < inputs) {
                const auto& slot = tr->srvs[i];
                log("x2w-compute-snapshot input capture=%u t%zu root=%d slot=%d logical=%u title=0x%llx descriptor=%08x,%08x,%08x,%08x",
                    capture, i, slot.a, slot.b, slot.root_heap_span ? pass.compute_constants.word(slot.a, slot.b) : UINT_MAX,
                    view.snapshot_address, view.words[0], view.words[1], view.words[2], view.words[3]);
                snapshot(SnapshotPart::input, static_cast<UINT>(i), view.resource, view.offset, view.bytes, !view.transition);
            } else {
                snapshot(SnapshotPart::output_before, static_cast<UINT>(i - inputs), view.resource, view.offset, view.bytes, false);
            }
        }
        if (mapped_heap.slot_map.resource)
            snapshot(SnapshotPart::heap_map, 0, mapped_heap.slot_map.resource, mapped_heap.slot_map.offset, mapped_heap.map_bytes, true);
        if (!mapped_heap.snapshot.empty()) {
            wchar_t folder[MAX_PATH]{}, path[MAX_PATH]{};
            const DWORD size = GetEnvironmentVariableW(L"X2W_DRAW_DUMP_DIR", folder, MAX_PATH);
            if (size && size < MAX_PATH) {
                if (swprintf_s(path, L"%ls/compute-%016llx-%u-views-0.bin", folder, key, capture) > 0)
                    write_file(path, mapped_heap.snapshot.data(), mapped_heap.snapshot.size() * sizeof(mapped_heap.snapshot.front()));
                auto& unresolved = mapped_heap.unresolved;
                if (!unresolved.empty() &&
                    swprintf_s(path, L"%ls/compute-%016llx-%u-unresolved-0.bin", folder, key, capture) > 0)
                    write_file(path, unresolved.data(), unresolved.size() * sizeof(unresolved.front()));
                const auto& reasons = mapped_heap.unresolved_reasons;
                for (std::size_t i = 0; i < reasons.size(); ++i)
                    log("x2w-compute-snapshot unresolved key=%016llx capture=%u reason=%zu %s", key, capture, i + 1, reasons[i]);
            }
        }
    }
    // A directly indexed root needs its sampler heap set before the root signature; another program keeps whatever
    // sampler heap is bound.
    ID3D12DescriptorHeap* const samplers = tr->sampler_heap_bytes ? pass.sampler_heap.Get() : nullptr;
    if (mapped_heap.descriptors || !pass.heap_set || (samplers && pass.bound_sampler_heap != samplers)) {
        x2w_startup::bind_translated_heaps(list, heap, samplers);
        pass.heap_set = !mapped_heap.descriptors;
        pass.bound_sampler_heap = samplers;
    }
    list->SetPipelineState(tr->pipeline.Get());
    list->SetComputeRootSignature(tr->root.Get());
    if (!tr->uds.empty()) list->SetComputeRoot32BitConstants(0, static_cast<UINT>(tr->uds.size()), values, 0);
    if (n || mapped_heap.descriptors)
        list->SetComputeRootDescriptorTable(1, {heap->GetGPUDescriptorHandleForHeapStart().ptr + u64{first} * draw_heap_increment});
    // Indexed atomic UAVs: one {stride, count} pair per atomic output, at parameter 2 + its UAV index,
    // matching the root signature create_compute_pipeline built.
    UINT atomic_parameter = 2;
    for (std::size_t i = inputs; i < count; ++i) {
        if (!views[i].atomic) continue;
        const UINT pair[2] = {views[i].atomic_stride, views[i].atomic_count};
        list->SetComputeRoot32BitConstants(atomic_parameter++, 2, pair, 0);
    }
#ifdef X2W_NATIVE_SHADERS
    MeshColorPair color_pair;
    if (probe_selects(compute_color_keys(), key)) {
        for (std::size_t i = inputs; i < count; ++i) {
            const auto& output = views[i];
            if (!output.texture || output.desc.uav.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
                output.desc.uav.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D) continue;
            color_pair = begin_color_pair(self, list, key, x, output.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (color_pair.buffer) break;
        }
    }
#endif
    if (dispatch.signature) {
        const bool reads_argument = mapped_heap.reads_argument ||
            std::any_of(views.begin(), views.begin() + inputs, [&](const auto& view) { return view.resource == dispatch.argument; });
        require_state(self, dispatch.argument, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
            (reads_argument ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON));
        dred_marker(list, "ei-cs-xlat", key);
        list->ExecuteIndirect(dispatch.signature, 1, dispatch.argument, dispatch.offset, nullptr, 0);
    } else {
        dred_marker(list, "cs-xlat", key);
        list->Dispatch(x, y, z);
    }
    for (std::size_t i = 0; i < inputs; ++i) {
        const auto& view = views[i];
        if (view.input_source == 2 && !view.described) {
            InterlockedIncrement(&compute_inputs_snapshot);
            InterlockedExchangeAdd(&compute_inputs_snapshot_kib, static_cast<LONG>((view.bytes + 1023) / 1024));
        }
    }
    for (std::size_t i = inputs; i < count; ++i) {  // a later dispatch on this list reads what this one wrote
        const auto& output = views[i];
        if (!output.resource) continue;
        if (!output.texture && output.bytes)
            invalidate_indirect_copy_range(self, output.resource, output.offset, output.bytes);
        if (output.mixed_copied_output) {
            if (copied_uav_writeback_on()) note_copied_uav_write(pass, output.resource, output.offset, output.bytes);
        } else if (output.resource && !output.texture) {
            diag_placed_touch(output.resource, false);
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = output.resource;
        list->ResourceBarrier(1, &barrier);
    }
    for (std::size_t i = inputs; i < count; ++i) {
        const auto& view = views[i];
        if (view.depth_update == SIZE_MAX) continue;
        auto& update = pass.depth_plane_updates[view.depth_update];
        if (update.plane == DepthUavPlane::stencil) {
            copy_stencil_view(self, update, view.desc.uav, StencilCopyDirection::to_depth_stencil);
            static LONG samples;
            if (first_calls(samples, 8))
                log("x2w-depth-plane stencil writeback frame=%ld depth=%p twin=%p",
                    InterlockedCompareExchange(&frame_number, 0, 0), update.depth, update.twin.Get());
        } else if (dispatch.signature || (x && y && z)) {
            update.depth_written = true;
        }
    }
#ifdef X2W_NATIVE_SHADERS
    color_pair.copy(self, list, color_pair.after_offset);
#endif
    if (capture)
        for (std::size_t i = inputs; i < count; ++i) {
            const auto& output = views[i];
            if (!output.texture)
                snapshot(SnapshotPart::output_after, static_cast<UINT>(i - inputs), output.resource, output.offset, output.bytes, false);
        }
    for (std::size_t i = inputs; i < count; ++i)
        if (views[i].mixed_copied_output)
            trace_indirect_argument_write(self, views[i].resource, views[i].offset, views[i].bytes, key, "compute");
    static std::array<LONG, std::tuple_size_v<ProbeKeys>> traced_successes{};
    const auto& trace_keys = compute_trace_keys();
    const auto traced = trace_keys.front() ? std::find(trace_keys.begin(), trace_keys.end(), key) : trace_keys.end();
    if (key && traced != trace_keys.end() && first_calls(traced_successes[traced - trace_keys.begin()], 2)) {
        log("x2w-scene compute %016llx frame=%ld recording=%lld dispatch=%u,%u,%u indirect=%u",
            key, InterlockedCompareExchange(&frame_number, 0, 0), compute_output_recording(self), x, y, z,
            static_cast<unsigned>(dispatch.signature != nullptr));
        for (std::size_t i = inputs; i < count; ++i) {
            const auto& output = views[i];
            if (!output.texture || !output.resource) continue;
            const auto desc = output.resource->GetDesc();
            log("x2w-scene compute %016llx u%zu target=%p format=%u size=%llux%u root=%d table_offset=%d",
                key, i - inputs, output.resource, static_cast<unsigned>(desc.Format), desc.Width, desc.Height,
                tr->uavs[i - inputs].a, tr->uavs[i - inputs].b);
        }
        if (has_alternate_nulls)
            log("x2w-scene compute %016llx packed aliases validated, alternate RGB UAVs %u and %u bound to null",
                key, alternate_nulls[0], alternate_nulls[1]);
    }
    // The translated root replaced the desktop compute root of the title and its arguments.
    restore_compute_root(pass, list);
    ++census.translated;
    ReleaseSRWLockExclusive(&draw_lock);
    static LONG checks;  // as translated draws do: the queue's execute drains the rest
    if ((InterlockedIncrement(&checks) & 63) == 1) check_device("translated dispatch", dispatch.signature ? 61 : 14);
    InterlockedIncrement(&compute_dispatches_translated);
    static LONG logged;
    if (!dispatch.signature && first_calls(logged, 8))
        log("x2w-draw compute %016llx Dispatch(%u, %u, %u) translated: entry [%x %x %x %x], %zu inputs, %zu outputs", key, x, y, z,
            values[0], values[1], values[2], values[3], inputs, count - inputs);
    return nullptr;
}

// With the periodic totals: refused dispatches by the first refusal reason of their key, then every key by
// dispatch count. The per-call log lines above share one small budget, so they cannot rank keys.
void log_compute_census()
{
    struct Reason { const char* text; u64 keys, dispatches; };
    std::vector<Reason> reasons;
    std::vector<ComputeTranslation> keys;
    AcquireSRWLockShared(&draw_lock);
    for (const auto& item : compute_translations()) {
        const ComputeTranslation& tr = item.second;
        ComputeTranslation copy;
        copy.key = tr.key;
        copy.dispatches = tr.dispatches;
        copy.translated = tr.translated;
        copy.first_refusal = tr.first_refusal;
        std::memcpy(copy.refusal_words, tr.refusal_words, sizeof(copy.refusal_words));
        keys.push_back(copy);
        if (!tr.first_refusal) continue;
        auto found = std::find_if(reasons.begin(), reasons.end(), [&](const Reason& r) { return !std::strcmp(r.text, tr.first_refusal); });
        if (found == reasons.end()) found = reasons.insert(reasons.end(), Reason{tr.first_refusal, 0, 0});
        ++found->keys;
        found->dispatches += tr.dispatches - tr.translated;
    }
    ReleaseSRWLockShared(&draw_lock);
    if (keys.empty()) return;
    std::sort(reasons.begin(), reasons.end(), [](const Reason& a, const Reason& b) { return a.dispatches > b.dispatches; });
    std::sort(keys.begin(), keys.end(), [](const ComputeTranslation& a, const ComputeTranslation& b) { return a.dispatches > b.dispatches; });
    log("x2w-render compute census: %zu keys dispatched", keys.size());
    for (const Reason& r : reasons)
        log("x2w-render compute census reason \"%s\": %llu keys, %llu dispatches", r.text, r.keys, r.dispatches);
    for (std::size_t i = 0; i < keys.size(); ++i)
        log("x2w-render compute census key %016llx: %llu dispatches, %llu translated, first refusal: %s [%08x %08x %08x %08x]",
            keys[i].key, keys[i].dispatches, keys[i].translated, keys[i].first_refusal ? keys[i].first_refusal : "none",
            keys[i].refusal_words[0], keys[i].refusal_words[1], keys[i].refusal_words[2], keys[i].refusal_words[3]);
}

// Fixtures: the census without waiting for the frame that logs it.
extern "C" __declspec(dllexport) void x2w_d3d12_compute_census() { log_compute_census(); }

void scene_argument_probe(Wrapper* self, unsigned event, void* argument, u64 offset, const char* refused) {
    static const bool enabled = GetEnvironmentVariableW(L"X2W_SCENE_ARGUMENT_PROBE",nullptr,0) != 0;
    if (!enabled || !recording(self)) return;
    const LONG wanted = draw_dump_frame();
    const LONG frame = InterlockedCompareExchange(&frame_number, 0, 0);
    if (wanted ? frame != wanted : event != 27) return;
    auto& pass = pass_of(self);
    if (!pass.pipeline) return;
    const u64 key = pass.pipeline->own().compute_request_key;
    static const u64 input_key = probe_key("X2W_ARGUMENT_INPUT_KEY");
    static const u64 output_key = probe_key("X2W_ARGUMENT_OUTPUT_KEY");
    static const u64 indirect_key = probe_key("X2W_ARGUMENT_INDIRECT_KEY");
    if (!key || (event == 17 && key != input_key) || (event == 22 && key != output_key) ||
        (event == 27 && key != indirect_key)) return;
    if (wanted) {
        static volatile LONG seen[28]{};
        const LONG previous = seen[event];
        if (previous == frame || InterlockedCompareExchange(&seen[event], frame, previous) != previous) return;
    } else {
        // A selected indirect pass can execute twice within the same frame.
        static LONG sampled;
        if (!first_calls(sampled, 8)) return;
    }
    ID3D12Resource* resource{}; bool upload = false;
    u64 entry = 0; std::uint32_t words[8]{}; UINT bytes = event == 17 ? 4 : 12;
    if (event != 27) {
        entry = pass.compute_tables.table(1).record(event == 17 ? 64 : 32,16);
        if (!entry || !x2w_local::readable(reinterpret_cast<void*>(entry),16)) return;
        if (!read_buffer_words(entry, words)) return;
        if (event == 17) {
            const char* why{};
            auto v = indirect_table_buffer(self,words,false,&why);
            const u64 guest = words[0] | (u64{words[1]&0xffff}<<32);
            UINT scalar = 0; SIZE_T got = 0;
            if (words[0]!=view_token_magic)
                ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(guest+36),&scalar,4,&got);
            log("x2w-argument-probe input frame=%ld guest=%llx cpuBytes=%zu cpu=%08x resolve=%s",frame_number,guest,got,scalar,why?why:"bound");
            if (v.bytes < 40) return;
            resource=v.resource; offset=v.offset+36; upload=v.upload;
        } else {
            ComputeTokenOutput token{};
            const char* why = words[0]==view_token_magic ? compute_token_output(self, words, token, key, false, false) : "no token";
            log("x2w-argument-probe after frame=%ld token=%u owner=%llx dispatch=%s view=%s",frame_number,words[1],token.guest_resource,refused?refused:"recorded",why?why:"bound");
            if (token.view.Buffer.FirstElement != 0 || token.backing.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER) return;
            auto* w=as_wrapper(reinterpret_cast<void*>(token.guest_resource));
            if (!w || w->own().kind != resource_kind) return;
            resource=static_cast<ID3D12Resource*>(w->own().real);
        }
    } else {
        auto* w=as_wrapper(argument);
        if (!w || w->own().kind != resource_kind) return;
        resource=static_cast<ID3D12Resource*>(w->own().real);
        const auto base = reinterpret_cast<u64>(w->own().title_memory);
        const auto* info = resource_info(w);
        UINT cpu[3]{};
        if (!wanted && info && base && offset <= UINT64_MAX - base && offset <= info->bytes && bytes <= info->bytes - offset &&
            copy_title_bytes(cpu, reinterpret_cast<const void*>(base + offset), sizeof(cpu)))
            log("x2w-argument-probe cpu frame=%ld key=%016llx offset=%llu placement=%u data=%08x,%08x,%08x",
                frame, key, offset, static_cast<unsigned>(info->placement), cpu[0], cpu[1], cpu[2]);
    }
    if (record_compute_buffer_probe(self, resource, offset, bytes, key, frame, event, upload))
        log("x2w-argument-probe copied frame=%ld event=%u owner=%p gpu=%llx offset=%llu bytes=%u",
            frame, event, argument, resource->GetGPUVirtualAddress(), offset, bytes);
}
