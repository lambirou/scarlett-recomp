// Included after the resource creation and descriptor handlers.
struct MemoryShaderResourceView {
    D3D12_SHADER_RESOURCE_VIEW_DESC view;
    u64 address;
};
static_assert(offsetof(MemoryShaderResourceView, address) == 0x28);

bool same_texture_description(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width &&
           a.Height == b.Height && a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels &&
           a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality && a.Layout == b.Layout && a.Flags == b.Flags;
}

bool tiled_bc_srv(const D3D12_RESOURCE_DESC& r)
{
    return r.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && r.DepthOrArraySize == 1 &&
           r.MipLevels == 1 && r.SampleDesc.Count == 1 && r.SampleDesc.Quality == 0 &&
           (r.Format == DXGI_FORMAT_BC3_UNORM || r.Format == DXGI_FORMAT_BC7_UNORM) &&
           static_cast<UINT>(r.Layout) == 0x105 && r.Alignment == 0 &&
           (r.Flags == D3D12_RESOURCE_FLAG_NONE || static_cast<UINT>(r.Flags) == 0x300000) &&
           r.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && r.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
           // A single mip pads its pitch and height to whole 4 KiB tiles (Bc16Surface); the desktop
           // texture needs whole 4x4 blocks.
           r.Width && r.Height && r.Width % 4 == 0 && r.Height % 4 == 0;
}

// One line for the first publication of a view whose last tile row or column is partial. A published
// view gets a content summary, so a title run can tell console-tiled data from zeros; a held one names
// why it stays refused.
void log_partial_tile_view(const D3D12_RESOURCE_DESC& r, u64 address, const char* held, bool published)
{
    static LONG lines, unpublished;
    const auto bytes = x2w_startup::Bc16Surface(r).size();
    if (!published) {
        if (first_calls(unpublished, 8))
            log("x2w-d3d12 Device::slot70 partial-tile BC view %llux%u format %d layout 0x%x: %s, %llu tiled bytes",
                r.Width, r.Height, r.Format, static_cast<unsigned>(r.Layout), held ? held : "texture_unavailable", bytes);
        return;
    }
    if (!first_calls(lines, 64)) return;
    const auto* data = reinterpret_cast<const unsigned char*>(address);
    const auto nonzero = [&](u64 from) {
        unsigned count = 0;
        for (u64 i = from; i < from + 4096; ++i) count += data[i] != 0;
        return count;
    };
    // publish_tiled_texture already found the whole range readable.
    log("x2w-d3d12 Device::slot70 partial-tile BC view %llux%u format %d layout 0x%x: published, %llu tiled bytes, "
        "nonzero first/last 4 KiB %u/%u hash %016llx", r.Width, r.Height, r.Format, static_cast<unsigned>(r.Layout),
        bytes, nonzero(0), nonzero(bytes - 4096), hash_memory(data, static_cast<std::size_t>(bytes)));
}

// The size the XG stand-in reports for a description: desktop copyable footprints rounded to 64 KiB.
u64 xg_reported_bytes(Wrapper* device, const D3D12_RESOURCE_DESC& desc)
{
    const x2w_startup::SliceFootprints plan(device_of(device), sanitized(desc), 1);
    return plan.size == UINT64_MAX ? 0 : (plan.size + 0xFFFF) & ~u64{0xFFFF};
}

bool supports_placed_memory_srv(const D3D12_RESOURCE_DESC& r, const D3D12_SHADER_RESOURCE_VIEW_DESC& v);
// The shapes slot 70 took before address_texture.h, or a texture in a console layout gfx10_layout.h
// addresses with a view that stays inside it.
bool supports_memory_srv(const D3D12_RESOURCE_DESC& r, const D3D12_SHADER_RESOURCE_VIEW_DESC& v)
{
    if (supports_placed_memory_srv(r, v)) return true;
    return console_layout_srv(r) && x2w_startup::address_view_fits(r, v);
}

bool supports_placed_memory_srv(const D3D12_RESOURCE_DESC& r, const D3D12_SHADER_RESOURCE_VIEW_DESC& v)
{
    if (r.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return x2w_startup::supports_buffer_memory_srv(r, v);
    if (x2w_startup::bc64::supports(r)) {
        if (v.Format != r.Format || v.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
            return false;
        if (v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
            const auto& a = v.Texture2DArray;
            return r.DepthOrArraySize == 2 && a.FirstArraySlice < r.DepthOrArraySize && a.ArraySize > 0 &&
                   a.ArraySize <= r.DepthOrArraySize - a.FirstArraySlice && a.MostDetailedMip < r.MipLevels &&
                   a.MipLevels > 0 && a.MipLevels <= r.MipLevels - a.MostDetailedMip &&
                   a.PlaneSlice == 0 && a.ResourceMinLODClamp == 0;
        }
        return r.DepthOrArraySize == 1 && v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
               v.Texture2D.MostDetailedMip < r.MipLevels && v.Texture2D.MipLevels > 0 &&
               v.Texture2D.MipLevels <= r.MipLevels - v.Texture2D.MostDetailedMip &&
               !v.Texture2D.PlaneSlice && v.Texture2D.ResourceMinLODClamp == 0;
    }
    if (x2w_startup::supports_single_element_srv(r, v)) return true;
    if (x2w_startup::supports_volume_memory_srv(r, v)) return true;
    return r.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && r.Width && r.Height &&
           r.DepthOrArraySize == 1 && r.MipLevels == 1 && r.SampleDesc.Count == 1 && r.SampleDesc.Quality == 0 &&
           (r.Format == DXGI_FORMAT_R8_UNORM || tiled_bc_srv(r)) && v.Format == r.Format && !(r.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
           v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
           v.Shader4ComponentMapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING &&
           v.Texture2D.MostDetailedMip == 0 && v.Texture2D.MipLevels == 1 && v.Texture2D.PlaneSlice == 0 &&
           v.Texture2D.ResourceMinLODClamp == 0.0f;
}

// The layout tables describe the bytes independently of the desktop adapter's format support.
bool desktop_address_view_supported(Wrapper* device, const D3D12_RESOURCE_DESC& r,
                                    const D3D12_SHADER_RESOURCE_VIEW_DESC& v)
{
    auto* const desktop = device_of(device);
    D3D12_FEATURE_DATA_FORMAT_INFO planes{r.Format};
    if (FAILED(desktop->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &planes, sizeof(planes))) || planes.PlaneCount != 1)
        return false;

    D3D12_FEATURE_DATA_FORMAT_SUPPORT view{v.Format};
    if (FAILED(desktop->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &view, sizeof(view))) ||
        !(view.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)))
        return false;

    D3D12_FEATURE_DATA_FORMAT_SUPPORT storage{r.Format};
    if (r.Format == v.Format) storage = view;
    else if (FAILED(desktop->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &storage, sizeof(storage)))) return false;
    const UINT req = r.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D   ? D3D12_FORMAT_SUPPORT1_TEXTURE3D
                     : r.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? D3D12_FORMAT_SUPPORT1_TEXTURE1D
                                                                         : D3D12_FORMAT_SUPPORT1_TEXTURE2D;
    return (storage.Support1 & req) &&
           (v.ViewDimension != D3D12_SRV_DIMENSION_TEXTURECUBE || (storage.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURECUBE)) &&
           (r.MipLevels == 1 || (storage.Support1 & D3D12_FORMAT_SUPPORT1_MIP));
}

bool memory_srv_destination(u64 handle)
{
    bool valid = false;
    TableReadLock tables;
    for (const auto& heap : heap_infos()) {
        if (heap.type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !heap.increment) continue;
        const u64 base = heap.title_cpu ? heap.title_cpu : heap.desktop_cpu;
        if (base && handle >= base && (handle - base) % heap.increment == 0 &&
            (handle - base) / heap.increment < (heap.title_cpu ? heap.logical_count : heap.count)) {
            valid = true;
            break;
        }
    }
    return valid;
}

// With X2W_RESOURCE_INDEX_CHECK=1 (or 2, see resource_index_check_mode), every memory SRV call (a full pass, for tests) checks that each live resource with title
// memory is in the address index (entries are never removed, so it stays there after a release). A miss is logged and ends the process with code 3; this is a test mode only.
void check_resource_address_index()
{
    if (resource_index_check_mode() == 0) return;
    AcquireSRWLockShared(&note_lock);
    std::optional<u64> missing;
    for (const auto& [wrapper, info] : resource_infos()) {
        const u64 base = reinterpret_cast<u64>(wrapper->own().title_memory);
        if (!base || InterlockedCompareExchange(&wrapper->own().refs, 0, 0) <= 0 || resource_address_index().contains(base, wrapper))
            continue;
        missing = base;
        break;
    }
    const std::size_t entries = resource_address_index().size();
    ReleaseSRWLockShared(&note_lock);
    if (!missing) return;
    log("x2w-d3d12 resource address index misses a live resource at 0x%llx (index %zu entries)", *missing, entries);
    ExitProcess(3);
}

Wrapper* existing_memory_texture(u64 address, const D3D12_RESOURCE_DESC& desc)
{
    X2W_ZONE("srv existing_memory_texture scan");
    Wrapper* match = nullptr;
    AcquireSRWLockShared(&note_lock);
    // A null address never gets here (memory_srv_refusal), and the index holds no null base.
    resource_address_index().for_each_reaching(address, 1, [&](const Wrapper* wrapper) {
        const auto& info = resource_infos().at(wrapper);
        if (reinterpret_cast<u64>(wrapper->own().title_memory) != address ||
            wrapper->own().tiled_address_srv ||
            InterlockedCompareExchange(&wrapper->own().refs, 0, 0) <= 0 ||
            !same_texture_description(desc, info.console)) return false;
        if (match) {
            match = nullptr;
            return true;
        }
        match = const_cast<Wrapper*>(wrapper);
        return false;
    });
    ReleaseSRWLockShared(&note_lock);
    return match;
}

// A slot-70 R9G9B9E5 view can name the bytes of a GPU-written R32_UINT
// texture at the same console address. Keep the writer in the view token.
bool publish_rgb9e5_alias(Wrapper* self, const D3D12_RESOURCE_DESC* resource,
                         const MemoryShaderResourceView* input, u64 destination)
{
    static const bool enabled = x2w_local::env_on("X2W_D3D12_RGB9E5_ALIAS_COPY");
    if (!enabled || !destination || !x2w_local::readable(resource, sizeof(*resource)) ||
        resource->Format != DXGI_FORMAT_R9G9B9E5_SHAREDEXP || !x2w_local::readable(input, sizeof(*input)) ||
        !input->address || input->view.Format != DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
        !memory_srv_destination(destination)) return false;

    const auto target = sanitized(*resource);
    if (target.Flags != D3D12_RESOURCE_FLAG_NONE || !x2w_startup::address_view_fits(target, input->view)) return false;
    Wrapper* match = nullptr;
    AcquireSRWLockShared(&note_lock);
    resource_address_index().for_each_owner_reaching(input->address, 1, [&](const Wrapper* owner) {
        const auto& info = resource_infos().at(owner);
        if (reinterpret_cast<u64>(owner->own().title_memory) != input->address ||
            InterlockedCompareExchange(&owner->own().refs, 0, 0) <= 0 ||
            info.console.Format != DXGI_FORMAT_R32_UINT ||
            !(info.console.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            !x2w_startup::rgb9e5_alias_copy::supports(sanitized(info.console), target))
            return false;
        if (match) {
            match = nullptr;
            return true;
        }
        match = const_cast<Wrapper*>(owner);
        return false;
    });
    ReleaseSRWLockShared(&note_lock);
    if (!match) return false;

    u64 mirror = 0;
    const auto desktop = desktop_cpu_handle(destination, nullptr, nullptr, &mirror);
    if (!desktop || desktop == destination || !title_backed(destination, 32) ||
        !x2w_local::writable(reinterpret_cast<void*>(destination), 32)) return false;
    write_descriptor(device_of(self), desktop, mirror, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, [&](u64 handle) {
        device_of(self)->CreateShaderResourceView(nullptr, &input->view, {static_cast<SIZE_T>(handle)});
    });
    note_view(18, reinterpret_cast<u64>(match), 0, &input->view, ViewRecord::srv_desc_bytes, destination, desktop,
              true, ViewRecord::rgb9e5_alias);
    static LONG samples;
    if (first_calls(samples, 12))
        log("x2w-rgb9e5 view source=%p title=0x%llx dest=0x%llx size=%llux%u",
            match, input->address, destination, resource->Width, resource->Height);
    return true;
}

// An unmatched or interior view must not reinterpret bytes owned by a live resource.
bool address_resource_overlap(u64 address, u64 span)
{
    X2W_ZONE("srv address_resource_overlap scan");
    bool found = false;
    AcquireSRWLockShared(&note_lock);
    // Slot 70's generated views do not own guest memory. Keep their ranges
    // out of the placement search, even when many views share a page.
    resource_address_index().for_each_owner_reaching(address, span, [&](const Wrapper* wrapper) {
        if (InterlockedCompareExchange(&wrapper->own().refs, 0, 0) <= 0)
            return false;
        const auto& info = resource_infos().at(wrapper);
        const u64 bytes = info.bytes ? info.bytes
            : info.console.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? info.console.Width : 0;
        return found = x2w_startup::address_span_touches(address, span, reinterpret_cast<u64>(wrapper->own().title_memory), bytes);
    });
    ReleaseSRWLockShared(&note_lock);
    return found;
}

bool compute_address_conflicts(u64 address, u64 bytes, const ResourceAddressIndex::OwnerCoverage* coverage)
{
    return (!coverage || !resource_address_index().disjoint(*coverage, address, bytes)) &&
        address_resource_overlap(address, bytes);
}

bool compute_address_readable(u64 address, u64 bytes, const ResourceAddressIndex::OwnerCoverage* coverage,
                              bool require_xmem_backing)
{
    if (!bytes || bytes > UINT64_MAX - address || compute_address_conflicts(address, bytes, coverage)) return false;
    const auto module = GetModuleHandleW(L"xmem.dll");
    const auto query = module ? reinterpret_cast<X2WXMemReadSnapshot>(
        GetProcAddress(module, "x2w_xmem_read_snapshot_ranges")) : nullptr;
    if (!query) return !require_xmem_backing;
    constexpr u64 page_bytes = x2w_xmem_writeback_page_bytes;
    while (bytes) {
        const auto span = (std::min)(bytes, page_bytes - address % page_bytes);
        std::array<X2WXMemSnapshotAliases::Span, x2w_xmem_tracked_views - 1> others{};
        X2WXMemSnapshotAliases aliases{others.data(), others.size()};
        if (!query(nullptr, address, span, TRUE, &aliases) && (aliases.tracked || require_xmem_backing)) return false;
        for (std::size_t i = 0; i < aliases.count; ++i)
            if (compute_address_conflicts(aliases.spans[i].address, aliases.spans[i].bytes, coverage)) return false;
        address += span;
        bytes -= span;
    }
    return true;
}

// A live render-target, depth or UAV resource overlapping the texel is written on the desktop side, so its
// title memory does not hold the texel. For a resource of unknown size, its base is the only known byte.
bool gpu_written_overlap(u64 address, UINT texel_bytes)
{
    X2W_ZONE("srv gpu_written_overlap scan");
    constexpr UINT gpu_written = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    bool found = false;
    AcquireSRWLockShared(&note_lock);
    resource_address_index().for_each_reaching(address, texel_bytes, [&](const Wrapper* wrapper) {
        const auto& info = resource_infos().at(wrapper);
        const u64 bytes = info.bytes ? info.bytes : info.console.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? info.console.Width : 0;
        return found = x2w_startup::address_span_touches(address, texel_bytes, reinterpret_cast<u64>(wrapper->own().title_memory), bytes) &&
            (static_cast<UINT>(info.console.Flags) & gpu_written) && InterlockedCompareExchange(&wrapper->own().refs, 0, 0) > 0;
    });
    ReleaseSRWLockShared(&note_lock);
    return found;
}

Wrapper* existing_memory_buffer(Wrapper* device, u64 address, u64 bytes, bool allow_deferred)
{
    X2W_ZONE("srv existing_memory_buffer scan");
    if (!address || !bytes) return nullptr;
    const auto placed = placed_buffer_range(device, address, bytes);
    if (placed.reject) return nullptr;
    if (placed.owner) {
        if (InterlockedCompareExchange(&placed.owner->own().refs, 0, 0) <= 0) return nullptr;
        const auto* info = resource_info(placed.owner);
        if (!info || info->console.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            (info->console.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
            return nullptr;
        return const_cast<Wrapper*>(placed.owner);
    }
    Wrapper* match = nullptr;
    Wrapper* logical_match = nullptr;
    bool logical_ambiguous = false;
    bool ambiguous = false;
    AcquireSRWLockShared(&note_lock);
    resource_address_index().for_each_reaching(address, 1, [&](const Wrapper* wrapper) {
        const auto& info = resource_infos().at(wrapper);
        const auto* deferred_device = wrapper->own().deferred_address_srv_device;
        if ((deferred_device && (!allow_deferred || deferred_device != device)) ||
            info.placement != Placement::none ||
            wrapper->own().exact_copy || info.console.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            (info.console.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
            InterlockedCompareExchange(&wrapper->own().refs, 0, 0) <= 0)
            return false;
        const u64 base = reinterpret_cast<u64>(wrapper->own().title_memory);
        const u64 width = info.console.Width;
        if (!base || address < base || address - base >= width || bytes > width - (address - base))
            return false;
        if (deferred_device) {
            logical_ambiguous |= logical_match != nullptr;
            logical_match = const_cast<Wrapper*>(wrapper);
            return false;
        }
        if (match) {
            ambiguous = true;
            return true;
        }
        match = const_cast<Wrapper*>(wrapper);
        return false;
    });
    ReleaseSRWLockShared(&note_lock);
    if (ambiguous) return nullptr;
    return match ? match : logical_ambiguous ? nullptr : logical_match;
}

// Backing for unplaced buffer memory SRVs: 64 KiB page-aligned placed resource on an existing heap
// (OpenExistingHeapFromAddress zero-copy aliasing on hardware, allocations up to 256 MiB) or committed UPLOAD
// buffer (fallback).
struct UnplacedBufferEntry {
    Wrapper* device = nullptr;
    void* allocation_base = nullptr;
    u64 page_start = 0;
    u64 page_span = 0;
    bool is_upload = false;
    bool exact = false;  // starts at the view address (a structured view whose stride does not divide the page offset)
    x2w_startup::ComPtr<ID3D12Resource> resource;
    Wrapper* wrapper = nullptr;
};

std::mutex unplaced_buffer_mutex;
x2w_startup::UnplacedBufferCache<UnplacedBufferEntry> unplaced_buffers;
struct ComputeAddressMirror {
    Wrapper* device;
    u64 title;
    u64 width;
    x2w_startup::ComPtr<ID3D12Resource> backing;
};
std::unordered_map<Wrapper*, ComputeAddressMirror> compute_address_mirrors;
x2w_startup::AddressIndex<Wrapper*> compute_address_mirror_ranges;
using ComputePageCache = std::unordered_map<u64, std::weak_ptr<LeasedComputeRead>>;
std::unordered_map<Wrapper*, ComputePageCache> compute_address_pages;

// unplaced_buffer_mutex held. Only the recordings (and the submission
// snapshot) retain a generation. The copy/draw queues retain the GPU resource.
std::shared_ptr<LeasedComputeRead> compute_address_page(Wrapper* device, u64 base)
{
    auto& pages = compute_address_pages[device];
    if (const auto known = pages.find(base); known != pages.end()) {
        auto read = known->second.lock();
        if (read && read->pin.matches(base)) return read;
        pages.erase(known);
    }
    auto read = std::make_shared<LeasedComputeRead>();
    read->guest_page = base;
    if (!read->pin.open(base)) return {};
    auto* desktop = device_of(device);
    constexpr auto bytes = x2w_startup::XMemReadPage::bytes;
    const auto desc = x2w_startup::linear_detail::buffer(bytes, D3D12_RESOURCE_FLAG_NONE);
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    if (!desktop || FAILED(desktop->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&read->backing)))) return {};
    auto& buffers = linear_buffers();
    if (buffers.adopt(desktop, read->backing.Get(), read->pin.data(), bytes, nullptr, 0, 0, false, true) != S_OK)
        return {};
    read->owner = &buffers;
    x2w_budget::committed(desktop, read->backing.Get(), D3D12_HEAP_TYPE_DEFAULT);
    pages.emplace(base, read);
    static u64 created;
    if (!(++created & 1023)) {
        for (auto it = pages.begin(); it != pages.end();) {
            if (it->second.expired()) it = pages.erase(it);
            else ++it;
        }
    }
    if (x2w_budget::enabled() && (created == 1 || !(created & 1023)))
        log("x2w-d3d12 address SRV leased pages created=%llu cached=%zu", created, pages.size());
    return read;
}

std::shared_ptr<LeasedComputeRead> compute_address_page_lease(Wrapper* device, u64 page)
{
    std::lock_guard lock(unplaced_buffer_mutex);
    return compute_address_page(device, page);
}

HRESULT compute_address_mirror(Wrapper* device, Wrapper* owner, u64 address, u64 bytes, u64& offset,
                               x2w_startup::ComPtr<ID3D12Resource>& out,
                               std::shared_ptr<LeasedComputeRead>& leased) try
{
    std::lock_guard lock(unplaced_buffer_mutex);
    const auto title = owner ? reinterpret_cast<u64>(owner->own().title_memory) : 0;
    if (!title || !owner->own().unplaced_srv_backing || !bytes)
        return E_INVALIDARG;
    const bool deferred = owner->own().deferred_address_srv_device && owner->own().deferred_address_srv_device == device;
    if (!deferred && (!owner->own().real || owner->own().deferred_address_srv_device))
        return E_INVALIDARG;
    const auto* info = resource_info(owner);
    if (!info || info->console.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        !x2w_startup::unplaced_buffer_covers(title, info->console.Width, address, bytes))
        return E_INVALIDARG;
    const auto page_offset = address % x2w_startup::XMemReadPage::bytes;
    if (owner->own().unplaced_title_type == MEM_MAPPED &&
        bytes <= x2w_startup::XMemReadPage::bytes - page_offset && page_offset % sizeof(UINT) == 0) {
        leased = compute_address_page(device, address - page_offset);
        if (leased) {
            offset = page_offset;
            out = leased->backing;
            return S_OK;
        }
    }
    if (const auto found = compute_address_mirrors.find(owner); found != compute_address_mirrors.end()) {
        const auto& entry = found->second;
        if (entry.device != device || entry.title != title ||
            !x2w_startup::unplaced_buffer_covers(title, entry.width, address, bytes))
            return E_INVALIDARG;
        offset = address - title;
        out = entry.backing;
        return S_OK;
    }
    // A private mirror has no GPU writer. A different slot-70 view into the same title bytes can
    // share it, with its own descriptor offset and bounds. Refresh still runs at each submission.
    compute_address_mirror_ranges.for_each_reaching(address, 1, [&](Wrapper* key) {
        const auto& candidate = compute_address_mirrors.at(key);
        if (candidate.device != device ||
            !x2w_startup::unplaced_buffer_covers(candidate.title, candidate.width, address, bytes))
            return false;
        const auto at = address - candidate.title;
        if (at % sizeof(UINT)) return false;
        // Rebase the rounded refresh to the new backing and check any extra source bytes it covers.
        constexpr u64 refresh_page = 4096;
        const auto begin = at & ~(refresh_page - 1);
        const auto last = at + bytes - 1;
        const auto end = last + (std::min)(candidate.width - last, refresh_page - last % refresh_page);
        if (x2w_local::probe_readable(candidate.title + begin, static_cast<std::size_t>(end - begin)) < end - begin)
            return false;
        offset = at;
        out = candidate.backing;
        return true;
    });
    if (out) return S_OK;

    auto* desktop = device_of(device);
    auto* original = static_cast<ID3D12Resource*>(owner->own().real);
    x2w_startup::ComPtr<ID3D12Device> original_device;
    if (!deferred && (FAILED(original->GetDevice(IID_PPV_ARGS(&original_device))) || original_device.Get() != desktop))
        return E_INVALIDARG;
    const auto desc = x2w_startup::linear_detail::buffer(info->console.Width, D3D12_RESOURCE_FLAG_NONE);
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    x2w_startup::ComPtr<ID3D12Resource> mirror;
    HRESULT hr = desktop->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&mirror));
    if (FAILED(hr)) return hr;
    x2w_startup::store_indexed(compute_address_mirror_ranges, compute_address_mirrors, owner, title, desc.Width,
                              ComputeAddressMirror{device, title, desc.Width, mirror});
    hr = linear_buffers().adopt(desktop, mirror.Get(), owner->own().title_memory, desc.Width, nullptr,
                                0, 0, false, true, owner->own().unplaced_title_type);
    if (hr != S_OK) {
        compute_address_mirror_ranges.erase(title, owner);
        compute_address_mirrors.erase(owner);
        return FAILED(hr) ? hr : E_UNEXPECTED;
    }
    x2w_budget::committed(desktop, mirror.Get(), D3D12_HEAP_TYPE_DEFAULT, x2w_budget::UploadOrigin::other,
                          x2w_budget::TextureOrigin::other, true);
    static u64 created, allocated;
    ++created;
    allocated += desc.Width;
    if (x2w_budget::enabled() && ((created & (created - 1)) == 0 || created % 1024 == 0))
        log("x2w-d3d12 compute address SRV mirrors created=%llu bytes=%llu", created, allocated);
    offset = address - title;
    out = std::move(mirror);
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

// Slot 70 allocates a whole committed buffer for each upload-backed view.
// Count exact views separately from page-aligned windows to show how much
// capacity could be saved by packing views. These are cumulative totals.
void note_unplaced_upload(bool exact, u64 bytes, u64 compact_bytes, const x2w_budget::Ticket* budget)
{
    if (!x2w_budget::enabled() || !budget) return;
    struct Totals { u64 objects = 0, payload = 0, committed = 0, compact = 0; };
    static Totals exact_totals, window_totals;  // unplaced_buffer_mutex
    auto& totals = exact ? exact_totals : window_totals;
    ++totals.objects;
    totals.payload += bytes;
    totals.committed += budget->bytes();
    if (compact_bytes) ++totals.compact;
    if ((totals.objects & (totals.objects - 1)) == 0 || totals.objects % 1024 == 0)
        log("x2w-d3d12 slot70 address SRV upload mode=%s objects=%llu payloadBytes=%llu committedBytes=%llu compact=%llu",
            exact ? "exact" : "window", totals.objects, totals.payload, totals.committed, totals.compact);
}

bool unplaced_upload_supports_tight_alignment(Wrapper* device, ID3D12Device* native)
{
    // D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT (Agility 1.618), also queried
    // when the compile-time Windows SDK predates the feature declaration.
    constexpr auto tight_alignment = static_cast<D3D12_FEATURE>(54);
    static Wrapper* last_device = nullptr;  // unplaced_buffer_mutex; wrapper addresses are never recycled
    static bool supported = false;
    if (last_device != device) {
        UINT tier = 0;
        supported = SUCCEEDED(native->CheckFeatureSupport(tight_alignment, &tier, sizeof(tier))) && tier >= 1;
        last_device = device;
    }
    return supported;
}

void clear_unplaced_buffers(Wrapper* device)
{
    std::lock_guard lock(unplaced_buffer_mutex);
    compute_address_pages.erase(device);
    for (auto it = compute_address_mirrors.begin(); it != compute_address_mirrors.end();) {
        if (it->second.device != device) { ++it; continue; }
        compute_address_mirror_ranges.erase(it->second.title, it->first);
        linear_buffers().discard(it->second.backing.Get());
        it = compute_address_mirrors.erase(it);
    }
    unplaced_buffers.clear_device(device, [](UnplacedBufferEntry& entry) {
        if (auto* wrapper = entry.wrapper) {
            retire_placement(wrapper);
            if (wrapper->own().budget) wrapper->own().budget->end_use();
            if (wrapper->own().backing_budget) wrapper->own().backing_budget->end_use();
            wrapper->own().real = nullptr;
            InterlockedDecrement(&wrapper->own().refs);
        }
    });
}

Wrapper* unplaced_memory_buffer(Wrapper* device, u64 address, u64 span_bytes, u64 elem_bytes, bool raw,
                                bool allow_deferred)
{
    if (address_resource_overlap(address, span_bytes)) return nullptr;
    u64 page_start = 0, page_span = 0;
    if (!x2w_startup::unplaced_buffer_extent(address, span_bytes, page_start, page_span))
        return nullptr;

    const auto nearby = placed_buffer_range(device, page_start, page_span, true);
    x2w_startup::PlacedBufferRange memory{};
    const bool page_available = !nearby.reject && !nearby.owner &&
        x2w_startup::measure_placed_buffer(reinterpret_cast<void*>(page_start), page_span, memory) && memory.covered;

    // A buffer view addresses whole elements from its base. When the base is the 64 KiB page start and the view address is not
    // a multiple of the element size past it, no FirstElement can name the address: back the view with an upload copy that
    // starts at the address itself. A neighboring placement or a partially
    // committed page also prevents a page alias, but can leave the view intact.
    const bool exact = !page_available || x2w_startup::unplaced_view_needs_exact_start(address, page_start, elem_bytes, raw);
    if (exact) {
        if (!page_available && span_bytes > (u64{16} << 20)) return nullptr;
        page_start = address;
        page_span = span_bytes;
        if (!x2w_startup::measure_placed_buffer(reinterpret_cast<void*>(page_start), page_span, memory) ||
            !memory.covered) return nullptr;
    }

    auto* desktop = device_of(device);
    if (!desktop) return nullptr;

    std::lock_guard lock(unplaced_buffer_mutex);
    const auto validate = [&](const UnplacedBufferEntry& entry) {
        if (entry.wrapper->own().deferred_address_srv_device && !allow_deferred) return false;
        x2w_startup::PlacedBufferRange verify{};
        return x2w_startup::measure_placed_buffer(reinterpret_cast<void*>(entry.page_start), entry.page_span, verify) &&
            verify.covered && verify.base == memory.base;
    };
    if (const auto* entry = unplaced_buffers.find(device, memory.base, exact, address, span_bytes, validate)) {
        if (entry->is_upload && entry->resource) {
            void* mapped = nullptr;
            D3D12_RANGE read_range{0, 0};
            if (FAILED(entry->resource->Map(0, &read_range, &mapped))) return nullptr;
            const bool copied = copy_title_bytes(mapped, reinterpret_cast<const void*>(entry->page_start),
                                                 static_cast<std::size_t>(entry->page_span));
            entry->resource->Unmap(0, nullptr);
            if (!copied) return nullptr;
        }
        return entry->wrapper;
    }

    x2w_startup::ComPtr<ID3D12Resource> native_resource;
    bool is_upload = false;
    u64 compact_bytes = 0;
    ID3D12Heap* heap = nullptr;
    x2w_budget::Ticket* backing_budget = nullptr;

    D3D12_FEATURE_DATA_EXISTING_HEAPS existing_support{};
    const bool existing_heaps_supported =
        SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &existing_support, sizeof(existing_support))) &&
        existing_support.Supported;

    if (existing_heaps_supported && memory.type == MEM_PRIVATE && !exact) {
        std::lock_guard placed_lock(placed_mutex);
        for (const auto& [known, h] : existing_heaps) {
            if (known == memory.base) {
                heap = h.real;
                backing_budget = h.budget;
                break;
            }
        }
        if (!heap && x2w_startup::unplaced_existing_heap_allowed(x2w_startup::allocation_bytes(memory.base))) {
            ID3D12Device3* device3 = nullptr;
            if (SUCCEEDED(desktop->QueryInterface(IID_PPV_ARGS(&device3)))) {
                if (SUCCEEDED(device3->OpenExistingHeapFromAddress(memory.base, IID_PPV_ARGS(&heap)))) {
                    backing_budget = x2w_budget::backing_heap(heap, 0);
                    existing_heaps.emplace_back(memory.base, ExistingHeap{heap, backing_budget});
                }
                device3->Release();
            }
        }
        if (heap) {
            const u64 base_u64 = reinterpret_cast<u64>(memory.base);
            const u64 heap_offset = page_start - base_u64;
            const u64 heap_size = heap->GetDesc().SizeInBytes;
            if (heap_offset <= heap_size && page_span <= heap_size - heap_offset) {
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                desc.Width = page_span;
                desc.Height = 1;
                desc.DepthOrArraySize = 1;
                desc.MipLevels = 1;
                desc.Format = DXGI_FORMAT_UNKNOWN;
                desc.SampleDesc.Count = 1;
                desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;

                desktop->CreatePlacedResource(heap, heap_offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                                              nullptr, IID_PPV_ARGS(&native_resource));
            }
        }
    }

    const bool deferred = !native_resource && allow_deferred;
    if (!native_resource && !deferred) {
        D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = page_span;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        const auto create = [&] {
            return desktop->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(native_resource.ReleaseAndGetAddressOf()));
        };
        const auto compact_size = x2w_startup::compact_unplaced_upload_bytes(exact, page_span);
        if (compact_size && unplaced_upload_supports_tight_alignment(device, desktop)) {
            // D3D12_RESOURCE_FLAG_USE_TIGHT_ALIGNMENT. Only alignment changes,
            // so the view still describes the same dedicated resource and range.
            desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x400);
            if (SUCCEEDED(create())) compact_bytes = compact_size;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        }
        if (native_resource || SUCCEEDED(create())) {
            is_upload = true;
            void* mapped = nullptr;
            D3D12_RANGE read_range{0, 0};
            if (FAILED(native_resource->Map(0, &read_range, &mapped))) return nullptr;
            const bool copied = copy_title_bytes(mapped, reinterpret_cast<const void*>(page_start), static_cast<std::size_t>(page_span));
            native_resource->Unmap(0, nullptr);
            if (!copied) return nullptr;
        }
    }

    if (!native_resource && !deferred) return nullptr;

    Wrapper* w = wrap(native_resource.Get(), resource_kind);
    if (!w) return nullptr;
    w->own().title_memory = reinterpret_cast<void*>(page_start);
    D3D12_RESOURCE_DESC rdesc{};
    rdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rdesc.Width = page_span;
    rdesc.Height = 1;
    rdesc.DepthOrArraySize = 1;
    rdesc.MipLevels = 1;
    rdesc.Format = DXGI_FORMAT_UNKNOWN;
    rdesc.SampleDesc.Count = 1;
    rdesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rdesc.Flags = is_upload || deferred ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;

    w->own().unplaced_srv_backing = true;
    w->own().exact_copy = exact;
    w->own().unplaced_title_type = memory.type;
    if (deferred) w->own().deferred_address_srv_device = device;
    try {
        note_resource(w, &rdesc, page_span);
        unplaced_buffers.add(UnplacedBufferEntry{device, memory.base, page_start, page_span, is_upload, exact, native_resource, w});
    } catch (const std::bad_alloc&) {
        w->own().real = nullptr;
        InterlockedDecrement(&w->own().refs);
        return nullptr;
    }
    if (deferred) {
        if (x2w_budget::enabled()) {
            static u64 objects, bytes; // unplaced_buffer_mutex
            ++objects;
            bytes += page_span;
            if ((objects & (objects - 1)) == 0 || objects % 1024 == 0)
                log("x2w-d3d12 slot70 address SRV deferred objects=%llu logicalBytes=%llu", objects, bytes);
        }
    } else if (!is_upload) {
        w->own().budget = x2w_budget::resource(desktop, native_resource.Get(), x2w_budget::placed);
        w->own().backing_budget = backing_budget;
        if (backing_budget) backing_budget->begin_use();
    } else {
        if (compact_bytes && x2w_budget::enabled()) {
            // The allocation-info query can report placed sizes when asked
            // about a tightly aligned desc. This resource is committed.
            w->own().budget = x2w_budget::attach(native_resource.Get(), x2w_budget::upload, compact_bytes, 1,
                                                x2w_budget::UploadOrigin::address_srv);
        } else {
            w->own().budget = x2w_budget::committed(desktop, native_resource.Get(), D3D12_HEAP_TYPE_UPLOAD,
                                                   x2w_budget::UploadOrigin::address_srv);
        }
        note_unplaced_upload(exact, page_span, compact_bytes, w->own().budget);
    }
    return w;
}

bool publish_logical_buffer_srv(Wrapper* device, Wrapper* buffer, const void* desc, std::size_t desc_bytes,
                                u64 destination)
{
    u64 mirror = 0;
    const auto desktop = desktop_cpu_handle(destination, nullptr, nullptr, &mirror);
    if (!desktop || desktop == destination) return false;
    // The translated consumer resolves the logical view. Keep the stand-in
    // desktop slot valid until the consumer binds the actual range.
    D3D12_SHADER_RESOURCE_VIEW_DESC null_view{};
    null_view.Format = DXGI_FORMAT_R32_UINT;
    null_view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    null_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_view.Buffer.NumElements = 1;
    write_descriptor(device_of(device), desktop, mirror, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, [&](u64 handle) {
        device_of(device)->CreateShaderResourceView(nullptr, &null_view, {static_cast<SIZE_T>(handle)});
    });
    note_view(18, reinterpret_cast<u64>(buffer), 0, desc, desc_bytes, destination, desktop, false);
    return true;
}

// Keep metadata for published tiled SRVs; allocate GPU memory only when a
// translated draw actually samples one. A later write to the same address is
// picked up by the uploader even when the description and view token are reused.
std::mutex tiled_srv_mutex;
struct TiledAddressTexture {
    Wrapper* device;
    Wrapper* resource;
    D3D12_RESOURCE_DESC desc;
    x2w_startup::ComPtr<ID3D12Resource> desktop;
};
std::unordered_map<Wrapper*, TiledAddressTexture> tiled_srv_textures;
std::unordered_multimap<u64, Wrapper*> tiled_srv_addresses;

bool partial_tiled_bc(const D3D12_RESOURCE_DESC& desc)
{
    return tiled_bc_srv(desc) && (desc.Width % 64 || desc.Height % 64);
}

bool latest_texture_write_is_rows(u64 address)
{
    AcquireSRWLockShared(&written_lock);
    const auto found = written_textures().find(address);
    const bool rows = found != written_textures().end() && found->second.desktop_rows;
    ReleaseSRWLockShared(&written_lock);
    return rows;
}

// A texture slot 70 reads in a console layout of gfx10_layout.h: not one of the shapes it read before
// (the single texel, the 0x105 BC3/BC7 surface and the 0x109 BC chains keep their own paths).
bool console_layout_srv(const D3D12_RESOURCE_DESC& desc)
{
    return x2w_startup::console_address_texture(desc) && !x2w_startup::single_element_bytes(desc) &&
           !tiled_bc_srv(desc) && !x2w_startup::bc64::supports(desc);
}

// One line for each new kind of slot-70 texture call (format, layout, shape class, view and outcome), so
// a run shows every shape a title asks for without a line per texture.
void log_address_kind(const char* outcome, const D3D12_RESOURCE_DESC& r, const D3D12_SHADER_RESOURCE_VIEW_DESC& v, u64 address)
{
    static std::mutex mutex;
    static std::unordered_map<u64, LONG> kinds;
    const u64 words[] = {static_cast<u64>(r.Format), static_cast<u64>(r.Layout), r.MipLevels > 1 ? 2u : 1u,
                         r.DepthOrArraySize > 1 ? 2u : 1u, static_cast<u64>(r.Flags), static_cast<u64>(r.Dimension),
                         static_cast<u64>(v.Format), static_cast<u64>(v.ViewDimension), reinterpret_cast<u64>(outcome)};
    const u64 key = fnv_bytes(words, sizeof(words));
    std::lock_guard lock(mutex);
    if (kinds.size() >= 200 || kinds[key]++) return;
    log("x2w-d3d12 slot70 texture kind %zu: %s; first seen res{dim=%d fmt=%d size=%llux%ux%u mips=%u layout=0x%x flags=0x%x "
        "align=%llu} view{dim=%d fmt=%d map=0x%x} address=0x%llx", kinds.size(), outcome, r.Dimension, r.Format, r.Width,
        r.Height, r.DepthOrArraySize, r.MipLevels, static_cast<UINT>(r.Layout), static_cast<UINT>(r.Flags), r.Alignment,
        v.ViewDimension, v.Format, v.Shader4ComponentMapping, address);
}

// Bytes the texels of a by-address texture span at their address.
u64 address_texture_bytes(Wrapper* device, const D3D12_RESOURCE_DESC& desc)
{
    if (const UINT element = x2w_startup::single_element_bytes(desc)) return element;
    if (x2w_startup::bc64::supports(desc)) return x2w_startup::bc64::Chain(desc).bytes();
    if (console_layout_srv(desc)) return x2w_startup::gfx10::Layout(desc).bytes();
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        if (device) {
            const x2w_startup::SliceFootprints plan(device_of(device), sanitized(desc), desc.MipLevels ? desc.MipLevels : 1);
            if (plan.size != UINT64_MAX && plan.size) return plan.size;
        }
        return x2w_startup::volume_texture_bytes(desc);
    }
    return x2w_startup::Bc16Surface(desc).size();
}

// Why a console-layout description is not read from an address, or null. The two cases a partial-tile
// BC view is held for:
// - the latest XG stand-in copy to the address wrote desktop-footprint rows (only the opt-in BC7 4 KiB
//   copy records a tiled write; the 0x109 BC chains, which XG writes in their layout, keep their own
//   path and never come through here);
// - the layout runs past the size the XG stand-in reports for the description (the desktop copyable
//   footprints of a slice rounded up to 64 KiB, times the slices), which the title may not own. A volume
//   has one slice: its footprints already span every depth layer.
const char* console_address_hold(Wrapper* device, u64 address, const D3D12_RESOURCE_DESC& desc)
{
    if (latest_texture_write_is_rows(address)) return "console_layout_xg_rows";
    const x2w_startup::SliceFootprints plan(device_of(device), sanitized(desc), desc.MipLevels);
    if (plan.size == UINT64_MAX || !plan.size) return "console_layout_without_footprints";
    const u64 slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
    const u64 reported = ((plan.size + 0xFFFF) & ~u64{0xFFFF}) * slices;
    return x2w_startup::gfx10::Layout(desc).bytes() > reported ? "console_layout_beyond_xg_size" : nullptr;
}

// Why publish_tiled_texture (or the lookup of a live resource) gave no texture: the causes the census keeps apart
// (x2w_startup::texture_unavailable_cause).
const char* texture_unavailable_reason(Wrapper* device, const D3D12_RESOURCE_DESC& desc, bool published, bool unreadable)
{
    const u64 bytes = published ? address_texture_bytes(device, desc) : 0;
    return x2w_startup::texture_unavailable_cause(published, bytes, [unreadable] { return !unreadable; });
}

Wrapper* publish_tiled_texture(Wrapper* device, u64 address, const D3D12_RESOURCE_DESC& desc, bool& unreadable)
{
    unreadable = false;
    const auto bytes = address_texture_bytes(device, desc);
    // The transient upload ring accepts individual copies up to 64 MiB.
    if (bytes > x2w_startup::max_published_texture_bytes) return nullptr;
    unreadable = !x2w_local::readable(reinterpret_cast<const void*>(address), bytes);
    if (unreadable) return nullptr;
    std::lock_guard lock(tiled_srv_mutex);
    const auto [first, last] = tiled_srv_addresses.equal_range(address);
    for (auto it = first; it != last; ++it) {
        const auto& known = tiled_srv_textures.at(it->second);
        if (known.device == device && same_texture_description(known.desc, desc)) {
            AcquireSRWLockExclusive(&written_lock);
            ++written_textures()[address].generation;
            ReleaseSRWLockExclusive(&written_lock);
            return known.resource;
        }
    }
    Wrapper* resource = wrap(nullptr, resource_kind);
    if (!resource) return nullptr;
    resource->own().title_memory = reinterpret_cast<void*>(address);
    resource->own().tiled_address_srv = true;
    note_resource(resource, &desc, bytes);
    tiled_srv_textures.emplace(resource, TiledAddressTexture{device, resource, desc, {}});
    tiled_srv_addresses.emplace(address, resource);
    return resource;
}

ID3D12Resource* sampled_address_texture(Wrapper* resource, bool materialize)
{
    if (!resource || resource->own().kind != resource_kind) return nullptr;
    if (!resource->own().tiled_address_srv) return slot133_texture_backing(resource, materialize);
    std::lock_guard lock(tiled_srv_mutex);
    auto& sampled = tiled_srv_textures.at(resource);
    // An already-published token can outlive a write in a different layout.
    if ((partial_tiled_bc(sampled.desc) || console_layout_srv(sampled.desc)) &&
        latest_texture_write_is_rows(reinterpret_cast<u64>(resource->own().title_memory)))
        return nullptr;
    if (!sampled.desktop) {
        if (!materialize) return nullptr;
        const auto desc = sanitized(sampled.desc);
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const HRESULT hr = device_of(sampled.device)->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sampled.desktop));
        if (FAILED(hr)) {
            static LONG failures;
            if (first_calls(failures, 8)) log("x2w-d3d12 failed to materialize tiled memory SRV: 0x%08lx", hr);
            return nullptr;
        }
        x2w_budget::committed(device_of(sampled.device), sampled.desktop.Get(), D3D12_HEAP_TYPE_DEFAULT,
                              x2w_budget::UploadOrigin::other, x2w_budget::TextureOrigin::address_srv);
        x2w_startup::mark_packed_stand_in(sampled.desktop.Get(), desktop_format(sampled.desc.Format));
    }
    return sampled.desktop.Get();
}

// The first check that refuses a call, in the order the checks run; null when every check passes.
const char* memory_srv_refusal(const D3D12_RESOURCE_DESC* resource, const MemoryShaderResourceView* input, u64 destination)
{
    if (!destination) return "null_destination";
    const bool readable_input = x2w_local::readable(input, sizeof(*input));
    // An acceleration-structure view names its structure by address only; the resource description is not read.
    const bool as_view = readable_input && x2w_startup::is_as_srv(input->view);
    if (!as_view && !x2w_local::readable(resource, sizeof(*resource))) return "unreadable_resource";
    if (!readable_input) return "unreadable_view";
    if (as_view) {
        if (!x2w_startup::as_srv_location(input->view, input->address)) return "null_address";
        if (!x2w_startup::supports_as_memory_srv(input->view)) return "unsupported_description";
    } else {
        if (!input->address) return "null_address";
        if (!supports_memory_srv(*resource, input->view)) return "unsupported_description";
    }
    if (!memory_srv_destination(destination)) return "destination_outside_view_heaps";
    return nullptr;
}

// One line with every field the checks read; the caller rate-limits it.
void log_refused_memory_srv(const char* what, const char* reason, const D3D12_RESOURCE_DESC* resource,
                            const MemoryShaderResourceView* input, u64 destination)
{
    const bool resource_ok = resource && x2w_local::readable(resource, sizeof(*resource));
    const bool input_ok = x2w_local::readable(input, sizeof(*input));
    const u64 address = input_ok ? input->address : 0;
    char line[640];
    x2w_startup::report_refused_memory_srv(line, sizeof(line), what, reason, resource_ok ? resource : nullptr,
        input_ok ? &input->view : nullptr, address, address && x2w_local::readable(reinterpret_cast<const void*>(address), 1),
        destination, destination && memory_srv_destination(destination));
    log("%s", line);
}

// Counts a refusal (memory_srv_census) and logs its line while the first 8 refusals last, and also for
// the first refusal of each of the first few distinct shapes (MemorySrvCensus::detail_shapes).
void refuse_memory_srv(LONG& refused, const char* what, const char* reason, const D3D12_RESOURCE_DESC* resource,
                       const MemoryShaderResourceView* input, u64 destination)
{
    const bool within_limit = first_calls(refused, 8);
    const bool new_shape = memory_srv_census.note(reason, x2w_local::readable(resource, sizeof(*resource)) ? resource : nullptr);
    if (within_limit || new_shape) log_refused_memory_srv(what, reason, resource, input, destination);
}

// Counts a successful write (memory_srv_writes) and logs the first write to each of the first few
// distinct destination descriptors.
void note_memory_srv_write(const D3D12_RESOURCE_DESC* resource, const MemoryShaderResourceView* input, u64 destination)
{
    const u64 ordinal = memory_srv_writes.note(destination);
    if (!ordinal) return;
    char resource_text[224], view_text[256];
    x2w_startup::report_resource(resource_text, sizeof(resource_text), resource);
    x2w_startup::report_view(view_text, sizeof(view_text), &input->view);
    log("x2w-d3d12 memory SRV written %llu: dest=0x%llx address=0x%llx res{%s} view{%s}", ordinal, destination, input->address,
        resource_text, view_text);
}

// The placed buffer that holds `address`, as the pure resolver wants it; nothing found when no live one does.
x2w_startup::PlacedAsBuffer placed_as_buffer(const Wrapper* device, u64 address)
{
    x2w_startup::PlacedAsBuffer result;
    const auto placed = placed_buffer_range(device, address, 1);
    if (placed.reject) {
        result.ambiguous = true;
        return result;
    }
    if (!placed.owner || InterlockedCompareExchange(&placed.owner->own().refs, 0, 0) <= 0) return result;
    const auto* info = resource_info(placed.owner);
    auto* real = static_cast<ID3D12Resource*>(placed.owner->own().real);
    if (!info || !real) return result;
    result.found = true;
    result.title_base = reinterpret_cast<u64>(placed.owner->own().title_memory);
    result.gpu_base = real->GetGPUVirtualAddress();
    result.bytes = info->bytes;
    result.initial_state = info->initial_state;
    return result;
}

// Slot 70 with an acceleration-structure view: published through slot 18 with no resource and the
// desktop address; a refusal leaves the destination descriptor as it was.
void publish_as_srv(Wrapper* self, const D3D12_RESOURCE_DESC* resource, const MemoryShaderResourceView* input, u64 destination)
{
    static LONG refused;
    const u64 location = x2w_startup::as_srv_location(input->view, input->address);
    D3D12_SHADER_RESOURCE_VIEW_DESC resolved{};
    const auto refusal = x2w_startup::resolve_as_srv_desc(location, placed_as_buffer(self, location), input->view, resolved);
    if (refusal != x2w_startup::AsSrvRefusal::none) {
        refuse_memory_srv(refused, "unavailable acceleration structure at the supplied address",
                          x2w_startup::as_srv_refusal_name(refusal), resource, input, destination);
        return;
    }
    view_slot<18, 2>(self, 0, reinterpret_cast<u64>(&resolved), destination, 0);
}

// The console can place an element at a byte offset that FirstElement on
// the containing host buffer cannot express. Preserve the logical view so
// translated bindings can choose an aligned range when they consume it.
bool publish_buffer_srv_byte_offset(Wrapper* device, Wrapper* buffer, const MemoryShaderResourceView& input,
                                    u64 span_bytes, u64 first_bytes, u64 destination)
{
    const auto* info = buffer ? resource_info(buffer) : nullptr;
    if (!info || buffer->own().unplaced_srv_backing) return false;
    const auto base = reinterpret_cast<u64>(buffer->own().title_memory);
    if (!base || input.address < base || input.address - base >= info->console.Width ||
        span_bytes > info->console.Width - (input.address - base)) return false;
    const auto offset = input.address - base + first_bytes;
    if (offset % 4 || (span_bytes - first_bytes) % 4) return false;

    x2w_startup::BufferSrvByteOffset deferred{input.view, offset};
    deferred.view.Buffer.FirstElement = 0;
    return publish_logical_buffer_srv(device, buffer, &deferred, sizeof(deferred), destination);
}

// Slot 71 uses the console's 40-byte UAV description followed by the
// address, just as slot 70 does for SRVs. The host view targets the existing
// backing so later commands see writes through the same buffer.
void __stdcall device_memory_uav(Wrapper* self, const D3D12_RESOURCE_DESC* resource,
                                 const void* input, u64 destination)
{
    D3D12_RESOURCE_DESC requested{};
    std::array<unsigned char, ViewRecord::uav_desc_bytes + sizeof(u64)> record{};
    if (!resource || !input || !memory_srv_destination(destination) ||
        !copy_title_bytes(&requested, resource, sizeof(requested)) ||
        !copy_title_bytes(record.data(), input, record.size()) ||
        requested.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !requested.Width) return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    std::memcpy(&view, record.data(), ViewRecord::uav_desc_bytes);
    u64 address = 0;
    std::memcpy(&address, record.data() + ViewRecord::uav_desc_bytes, sizeof(address));
    const auto& b = view.Buffer;
    if (!address || view.ViewDimension != D3D12_UAV_DIMENSION_BUFFER || !b.NumElements || b.CounterOffsetInBytes)
        return;

    const bool raw = b.Flags == D3D12_BUFFER_UAV_FLAG_RAW && view.Format == DXGI_FORMAT_R32_TYPELESS &&
                     !b.StructureByteStride;
    const bool structured = b.Flags == D3D12_BUFFER_UAV_FLAG_NONE && view.Format == DXGI_FORMAT_UNKNOWN &&
                            b.StructureByteStride && b.StructureByteStride <= 2048 && b.StructureByteStride % 4 == 0;
    const bool typed = b.Flags == D3D12_BUFFER_UAV_FLAG_NONE && !b.StructureByteStride &&
                       view.Format != DXGI_FORMAT_UNKNOWN;
    const UINT element = raw ? 4 : structured ? b.StructureByteStride :
        typed ? x2w_startup::typed_buffer_format_bytes(desktop_format(view.Format)) : 0;
    if (!element || b.NumElements > (u64{1} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP) ||
        b.FirstElement > requested.Width / element) return;
    const u64 first = b.FirstElement * element;
    const u64 bytes = u64{b.NumElements} * element;
    if (bytes > requested.Width - first || address > UINT64_MAX - first) return;

    const u64 start = address + first;
    const auto placed = placed_buffer_range(self, start, bytes);
    auto* owner = placed.reject ? nullptr : const_cast<Wrapper*>(placed.owner);
    if (!owner || InterlockedCompareExchange(&owner->own().refs, 0, 0) <= 0 || !owner->own().real) return;
    auto* backing = static_cast<ID3D12Resource*>(owner->own().real);
    const u64 base = reinterpret_cast<u64>(owner->own().title_memory);
    const auto desc = backing->GetDesc();
    if (!base || start < base || desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return;

    const u64 offset = start - base;
    if (offset > desc.Width || bytes > desc.Width - offset || offset % element ||
        (raw && offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT)) return;
    if (typed) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desktop_format(view.Format)};
        constexpr UINT required = D3D12_FORMAT_SUPPORT1_BUFFER | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
        if (FAILED(device_of(self)->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            (support.Support1 & required) != required) return;
    }
    view.Buffer.FirstElement = offset / element;
    view_slot<19, 3>(self, reinterpret_cast<u64>(owner), 0, reinterpret_cast<u64>(&view), destination);
}

void __stdcall device_memory_srv(Wrapper* self, const D3D12_RESOURCE_DESC* resource,
                                 const MemoryShaderResourceView* input, u64 destination)
{
    X2W_ZONE("device_memory_srv");
    static LONG refused;
    check_resource_address_index();
    const char* reason = memory_srv_refusal(resource, input, destination);
    if ((!reason || !std::strcmp(reason, "unsupported_description")) &&
        input->view.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && publish_rgb9e5_alias(self, resource, input, destination)) {
        note_memory_srv_write(resource, input, destination);
        return;
    }
    if (reason) {
        refuse_memory_srv(refused, "unsupported memory SRV arguments", reason, resource, input, destination);
        return;
    }
    bool unreadable = false;
    // A single-element texture is published by address like a tiled view: its texel is read at offset 0.
    if (x2w_startup::supports_single_element_srv(*resource, input->view)) {
        if (gpu_written_overlap(input->address, x2w_startup::single_element_bytes(*resource))) {
            refuse_memory_srv(refused, "GPU-written resource at the supplied address", "gpu_written_resource", resource, input,
                              destination);
        } else if (Wrapper* texture = publish_tiled_texture(self, input->address, *resource, unreadable)) {
            view_slot<18, 2>(self, reinterpret_cast<u64>(texture), reinterpret_cast<u64>(&input->view), destination, 0);
            note_memory_srv_write(resource, input, destination);
        } else {
            refuse_memory_srv(refused, "unavailable texture at the supplied base and layout",
                              texture_unavailable_reason(self, *resource, true, unreadable), resource, input, destination);
        }
        return;
    }
    if (x2w_startup::is_as_srv(input->view)) {
        publish_as_srv(self, resource, input, destination);
        return;
    }
    if (resource->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        const u64 elem_bytes = x2w_startup::buffer_srv_element_bytes(input->view);
        const u64 first_bytes = input->view.Buffer.FirstElement * elem_bytes;
        const u64 view_bytes = u64{input->view.Buffer.NumElements} * elem_bytes;
        const u64 span_bytes = first_bytes + view_bytes;
        if (span_bytes > UINT64_MAX - input->address) {
            refuse_memory_srv(refused, "buffer address range overflows", "buffer_unavailable", resource, input, destination);
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC adjusted{};
        const auto resolve = [&](Wrapper* candidate, u64 address, const D3D12_SHADER_RESOURCE_VIEW_DESC& view) {
            const auto* info = candidate ? resource_info(candidate) : nullptr;
            return info && x2w_startup::resolve_buffer_srv_desc(
                reinterpret_cast<u64>(candidate->own().title_memory), info->console.Width,
                address, view, adjusted);
        };
        static const bool defer_address_srv = x2w_local::env_on("X2W_D3D12_DEFER_ADDRESS_SRV");
        const auto desktop_dest = defer_address_srv ? desktop_cpu_handle(destination) : 0;
        const bool allow_deferred = desktop_dest && desktop_dest != destination && title_backed(destination, 32) &&
                                    x2w_local::writable(reinterpret_cast<void*>(destination), 32);
        Wrapper* buffer = existing_memory_buffer(self, input->address, span_bytes, allow_deferred);
        bool resolved = resolve(buffer, input->address, input->view);
        if (!buffer || (!resolved && buffer->own().unplaced_srv_backing)) {
            auto view = input->view;
            view.Buffer.FirstElement = 0;
            const auto start = input->address + first_bytes;
            buffer = unplaced_memory_buffer(self, start, view_bytes, elem_bytes,
                                            view.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW, allow_deferred);
            resolved = resolve(buffer, start, view);
        }
        if (!resolved) {
            if (publish_buffer_srv_byte_offset(self, buffer, *input, span_bytes, first_bytes, destination)) {
                note_memory_srv_write(resource, input, destination);
                return;
            }
            refuse_memory_srv(refused, "unavailable buffer at the supplied address", "buffer_unavailable", resource, input,
                              destination);
            return;
        }
        if (buffer->own().deferred_address_srv_device) {
            if (!publish_logical_buffer_srv(self, buffer, &adjusted, ViewRecord::srv_desc_bytes, destination)) {
                refuse_memory_srv(refused, "unavailable buffer descriptor destination", "buffer_unavailable",
                                  resource, input, destination);
                return;
            }
        } else {
            view_slot<18, 2>(self, reinterpret_cast<u64>(buffer), reinterpret_cast<u64>(&adjusted), destination, 0);
        }
        note_memory_srv_write(resource, input, destination);
        return;
    }
    // A partial-tile view stays refused when the last XG stand-in copy to the address wrote desktop-footprint
    // rows, or when its padded tiles run past the size the stand-in reported, which the title may not own.
    bool first = false;
    const char* held = nullptr;
    if (partial_tiled_bc(*resource)) {
        {
            std::lock_guard lock(tiled_srv_mutex);
            first = !tiled_srv_addresses.count(input->address);
        }
        if (latest_texture_write_is_rows(input->address)) held = "partial_tile_xg_rows";
        else if (x2w_startup::Bc16Surface(*resource).size() > xg_reported_bytes(self, *resource))
            held = "partial_tile_beyond_xg_size";
    }
    Wrapper* texture = held ? nullptr
        : (tiled_bc_srv(*resource) || x2w_startup::bc64::supports(*resource))
            ? publish_tiled_texture(self, input->address, *resource, unreadable)
                                              : existing_memory_texture(input->address, *resource);
    if (first) log_partial_tile_view(*resource, input->address, held, texture != nullptr);
    // A new console-layout view reads the address only when there is no matching live resource.
    const char* outcome = tiled_bc_srv(*resource) || x2w_startup::bc64::supports(*resource) ? "published BC shape" : "existing resource";
    if (console_layout_srv(*resource)) {
        if ((!texture || !supports_placed_memory_srv(*resource, input->view)) &&
            !desktop_address_view_supported(self, *resource, input->view)) {
            held = "unsupported_desktop_format";
            texture = nullptr;
        } else if (!texture) {
            held = console_address_hold(self, input->address, *resource);
            if (!held && address_resource_overlap(input->address, address_texture_bytes(self, *resource)))
                held = "overlapping_resource";
            texture = held ? nullptr : publish_tiled_texture(self, input->address, *resource, unreadable);
            outcome = "published console layout";
        }
    }
    // A publication was attempted for a BC / console-layout view; any other view only looks up a live resource.
    const char* unavailable = texture || held ? nullptr
        : texture_unavailable_reason(self, *resource,
                                     tiled_bc_srv(*resource) || x2w_startup::bc64::supports(*resource) || console_layout_srv(*resource),
                                     unreadable);
    if (!texture) outcome = held ? held : unavailable;
    log_address_kind(outcome, *resource, input->view, input->address);
    if (!texture) {
        refuse_memory_srv(refused, "unavailable texture at the supplied base and layout", held ? held : unavailable,
                          resource, input, destination);
        return;
    }
    view_slot<18, 2>(self, reinterpret_cast<u64>(texture), reinterpret_cast<u64>(&input->view), destination, 0);
    note_memory_srv_write(resource, input, destination);
}
