// Desktop depth resources use color twins for unordered writes to their planes.
namespace depth_plane = x2w_startup::depth_plane_writeback;
namespace stencil_plane = x2w_startup::stencil_plane_writeback;

DepthUavPlane depth_plane_uav_candidate(const Wrapper* owner, const D3D12_RESOURCE_DESC& depth,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC& view, D3D12_COMMAND_LIST_TYPE type)
{
    static const bool enabled = x2w_local::env_on("X2W_D3D12_DEPTH_PLANE_UAV");
    if (!enabled || !owner || type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return DepthUavPlane::none;
    const auto* info = resource_info(owner);
    if (!info || static_cast<UINT>(info->console.Format) != 118 ||
        !(info->console.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return DepthUavPlane::none;
    auto twin = depth;
    twin.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const bool single = view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D && depth.DepthOrArraySize == 1;
    if (view.Format == DXGI_FORMAT_R16_UNORM && single && !view.Texture2D.MipSlice && !view.Texture2D.PlaneSlice) {
        twin.Format = DXGI_FORMAT_R16_TYPELESS;
        if (depth_plane::supports(twin, depth)) return DepthUavPlane::depth;
    }
    const auto& array = view.Texture2DArray;
    const bool stencil_2d = single && view.Texture2D.MipSlice < depth.MipLevels && view.Texture2D.PlaneSlice <= 1;
    const bool stencil_array = view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
        array.MipSlice < depth.MipLevels && array.PlaneSlice <= 1 && array.ArraySize &&
        array.FirstArraySlice < depth.DepthOrArraySize && array.ArraySize <= depth.DepthOrArraySize - array.FirstArraySlice;
    if (view.Format == DXGI_FORMAT_R8_UINT && (stencil_2d || stencil_array)) {
        twin.Format = DXGI_FORMAT_R8_TYPELESS;
        if (stencil_plane::supports(twin, depth)) return DepthUavPlane::stencil;
    }
    return DepthUavPlane::none;
}

template<class T>
x2w_startup::ComPtr<T> depth_plane_attachment(ID3D12Object* object, const GUID& key)
{
    x2w_startup::ComPtr<IUnknown> stored;
    UINT bytes = sizeof(IUnknown*);
    x2w_startup::ComPtr<T> interface_ptr;
    if (SUCCEEDED(object->GetPrivateData(key, &bytes, stored.GetAddressOf())) && stored)
        stored.As(&interface_ptr);
    return interface_ptr;
}

bool prepare_depth_plane_update(Wrapper* self, ID3D12Resource* depth, DepthPlaneUpdate& update)
{
    static constexpr GUID twin_id{0xef8b72c3, 0x8900, 0x4695, {0x84, 0xf8, 0xda, 0x98, 0xf5, 0x93, 0x47, 0x1d}};
    static constexpr GUID srv_id{0x8c0f941a, 0x136c, 0x4314, {0x85, 0xa0, 0x85, 0xc9, 0xc6, 0xae, 0xd6, 0x98}};
    static constexpr GUID dsv_id{0x134d0ab2, 0xea4a, 0x40b5, {0x99, 0x87, 0x8c, 0x27, 0xce, 0x61, 0x6e, 0x70}};
    auto* device = device_of(self->own().list_device);
    // Compute binding serializes preparation under draw_lock. The objects and
    // their immutable descriptors are retained by each recording that uses them.
    static std::unordered_map<ID3D12Device*, depth_plane::Pipeline> pipelines;
    auto& pipeline = pipelines[device];
    if (!pipeline.state && FAILED(depth_plane::create_pipeline(device, pipeline))) return false;

    update.depth = depth;
    update.plane = DepthUavPlane::depth;
    update.pipeline = pipeline;
    update.twin = depth_plane_attachment<ID3D12Resource>(depth, twin_id);
    if (update.twin) {
        update.srv = depth_plane_attachment<ID3D12DescriptorHeap>(update.twin.Get(), srv_id);
        update.dsv = depth_plane_attachment<ID3D12DescriptorHeap>(update.twin.Get(), dsv_id);
        if (!update.srv || !update.dsv) return false;
    } else {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R16_UNORM};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) return false;
        auto desc = depth->GetDesc();
        desc.Format = DXGI_FORMAT_R16_TYPELESS;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        desc.Alignment = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_DESCRIPTOR_HEAP_DESC srv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        const D3D12_DESCRIPTOR_HEAP_DESC dsv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_PPV_ARGS(&update.twin))) ||
            FAILED(device->CreateDescriptorHeap(&srv_heap, IID_PPV_ARGS(&update.srv))) ||
            FAILED(device->CreateDescriptorHeap(&dsv_heap, IID_PPV_ARGS(&update.dsv)))) return false;
        x2w_budget::committed(device, update.twin.Get(), D3D12_HEAP_TYPE_DEFAULT);
        const auto srv_view = depth_plane::srv_desc();
        const auto dsv_view = depth_plane::dsv_desc();
        device->CreateShaderResourceView(update.twin.Get(), &srv_view, update.srv->GetCPUDescriptorHandleForHeapStart());
        device->CreateDepthStencilView(depth, &dsv_view, update.dsv->GetCPUDescriptorHandleForHeapStart());
        if (FAILED(update.twin->SetPrivateDataInterface(srv_id, update.srv.Get())) ||
            FAILED(update.twin->SetPrivateDataInterface(dsv_id, update.dsv.Get())) ||
            FAILED(depth->SetPrivateDataInterface(twin_id, update.twin.Get()))) return false;
    }
    return retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(depth)) &&
           retain_with_recording(self, update.twin) &&
           retain_with_recording(self, update.srv) &&
           retain_with_recording(self, update.dsv);
}

bool prepare_stencil_plane_update(Wrapper* self, ID3D12Resource* depth, DepthPlaneUpdate& update)
{
    static constexpr GUID twin_id{0xfb05246c, 0x5124, 0x429c, {0x97, 0x31, 0x3d, 0xbe, 0x87, 0x88, 0x63, 0x55}};
    auto* device = device_of(self->own().list_device);
    const auto depth_desc = depth->GetDesc();
    auto twin_desc = depth_desc;
    twin_desc.Format = DXGI_FORMAT_R8_TYPELESS;
    twin_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    twin_desc.Alignment = 0;
    twin_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    stencil_plane::Footprints footprints;
    if (!stencil_plane::query_footprints(device, twin_desc, depth_desc, footprints)) return false;

    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    update.depth = depth;
    update.plane = DepthUavPlane::stencil;
    update.twin = depth_plane_attachment<ID3D12Resource>(depth, twin_id);
    if (!update.twin) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R8_UINT};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &twin_desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&update.twin)))) return false;
        x2w_budget::committed(device, update.twin.Get(), D3D12_HEAP_TYPE_DEFAULT);
        if (FAILED(depth->SetPrivateDataInterface(twin_id, update.twin.Get()))) return false;
    }
    update.stencil_rows = acquire_texture_copy_rows(self, footprints.scratch_bytes);
    if (!update.stencil_rows) return false;
    update.stencil_copies.resize(footprints.subresources.size());
    for (size_t i = 0; i < update.stencil_copies.size(); ++i)
        if (!stencil_plane::prepare(update.twin.Get(), update.stencil_rows, depth, footprints.subresources[i],
                                    update.stencil_copies[i])) return false;
    return retain_with_recording(self, x2w_startup::ComPtr<ID3D12Resource>(depth)) &&
        retain_with_recording(self, update.twin);
}

enum class StencilCopyDirection { to_twin, to_depth_stencil };

void copy_stencil_view(Wrapper* self, const DepthPlaneUpdate& update, const D3D12_UNORDERED_ACCESS_VIEW_DESC& view,
                       StencilCopyDirection direction)
{
    const bool seed = direction == StencilCopyDirection::to_twin;
    auto* list = static_cast<ID3D12GraphicsCommandList*>(self->own().real);
    const bool array = view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    const UINT mip = array ? view.Texture2DArray.MipSlice : view.Texture2D.MipSlice;
    const UINT first = array ? view.Texture2DArray.FirstArraySlice : 0;
    const UINT count = array ? view.Texture2DArray.ArraySize : 1;
    const UINT mips = update.twin->GetDesc().MipLevels;
    const auto before = tracked_depth_stencil_states(pass_of(self), update.depth);
    require_depth_stencil_states(self, update.depth,
                                 {before.depth, seed ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST});
    require_state(self, update.twin.Get(), seed ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT slice = first; slice < first + count; ++slice) {
        const auto& copy = update.stencil_copies[slice * mips + mip];
        require_state(self, update.stencil_rows, D3D12_RESOURCE_STATE_COPY_DEST);
        if (seed) copy.record_from_stencil(list);
        else copy.record_to_buffer(list);
        require_state(self, update.stencil_rows, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (seed) copy.record_to_twin(list);
        else copy.record_to_stencil(list);
    }
    require_depth_stencil_states(self, update.depth, before);
}

void flush_depth_plane_updates(Wrapper* self, Pass& pass)
{
    auto* list = static_cast<ID3D12GraphicsCommandList*>(self->own().real);
    for (const auto& update : pass.depth_plane_updates) {
        if (!update.depth_written) continue;
        // The R16 conversion uses graphics bindings, which it owns at Close.
        require_state(self, update.twin.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        require_state(self, update.depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (depth_plane::record(list, update.pipeline, update.twin.Get(), update.depth, update.srv.Get(),
                                update.srv->GetGPUDescriptorHandleForHeapStart(),
                                update.dsv->GetCPUDescriptorHandleForHeapStart())) {
            static LONG samples;
            if (first_calls(samples, 8))
                log("x2w-depth-plane writeback depth=%p twin=%p", update.depth, update.twin.Get());
        }
    }
}
