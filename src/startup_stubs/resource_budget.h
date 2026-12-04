#pragma once

#include "upload_budget.h"

#include <d3d12.h>
#include <cstdint>
#include <new>

namespace x2w_budget {

enum Category { placed, texture, buffer, upload, readback, heap, category_count };
inline constexpr const char* names[] = {"placed", "texture", "buffer", "upload", "readback", "heap"};
enum class UploadOrigin : unsigned {
    title_slot148, mesh86_slot148, mesh_probe_slot148, mesh86_map, upload_ring, snapshot_ring,
    address_srv, title_committed, linear_staging, other, count
};
inline constexpr const char* upload_origin_names[] = {
    "slot148-title", "slot148-mesh86", "slot148-probe", "mesh86-map", "upload-ring", "snapshot-ring",
    "address-srv", "title-committed", "linear-staging", "other"
};
inline constexpr unsigned upload_origin_count = static_cast<unsigned>(UploadOrigin::count);
static_assert(upload_origin_count == sizeof(upload_origin_names) / sizeof(upload_origin_names[0]));
inline constexpr UploadCreator upload_creator(UploadOrigin origin)
{
    constexpr UploadCreator creators[]{
        upload_slot148, upload_slot148, upload_slot148, upload_mesh86, upload_ring, upload_ring,
        upload_slot70, upload_slot27, upload_linear, upload_other
    };
    static_assert(sizeof(creators) / sizeof(creators[0]) == upload_origin_count);
    return creators[static_cast<unsigned>(origin)];
}

inline constexpr UploadOrigin upload_origin(UploadCreator creator)
{
    constexpr UploadOrigin origins[]{
        UploadOrigin::upload_ring, UploadOrigin::title_committed, UploadOrigin::address_srv,
        UploadOrigin::title_slot148, UploadOrigin::linear_staging, UploadOrigin::mesh86_map, UploadOrigin::other
    };
    static_assert(sizeof(origins) / sizeof(origins[0]) == upload_creator_count);
    return origins[creator];
}
enum class TextureOrigin : unsigned { slot133, slot27, slot76, slot127, address_srv, other, count };
inline constexpr const char* texture_origin_names[] = {"slot133", "slot27", "slot76", "slot127", "slot70-address", "other"};
inline constexpr unsigned texture_origin_count = static_cast<unsigned>(TextureOrigin::count);
static_assert(texture_origin_count == sizeof(texture_origin_names) / sizeof(texture_origin_names[0]));
enum class TextureUse : unsigned { srv, rt_ds_uav, deny_srv, count };
inline constexpr const char* texture_use_names[] = {"srv", "rt-ds-uav", "deny-srv"};
inline constexpr unsigned texture_use_count = static_cast<unsigned>(TextureUse::count);
static_assert(texture_use_count == sizeof(texture_use_names) / sizeof(texture_use_names[0]));

struct Counts {
    std::uint64_t bytes, objects;
};
using UploadCounts = Counts[upload_origin_count];
using TextureCounts = Counts[texture_origin_count][texture_use_count];
struct Snapshot {
    Counts live[category_count], retained[category_count];
    std::uint64_t unmeasured;
    UploadTally upload_live[upload_creator_count]{};
    UploadTally upload_retained[upload_creator_count]{};
};

inline bool sampled_texture_policy_enabled()
{
    static const bool on = [] {
        char value[2]{};
        return GetEnvironmentVariableA("X2W_D3D12_SAMPLED_TEXTURE_BUDGET", value, sizeof(value)) == 1 && value[0] == '1';
    }();
    return on;
}

inline bool enabled()
{
    static const bool on = [] {
        char value[2]{};
        return sampled_texture_policy_enabled() ||
            (GetEnvironmentVariableA("X2W_D3D12_BUDGET", value, sizeof(value)) == 1 && value[0] == '1');
    }();
    return on;
}

struct Counter {
    LONG64 bytes{}, objects{};
};
inline SRWLOCK lock = SRWLOCK_INIT;
inline Counter live[category_count], retained[category_count];
inline Counter upload_origins[upload_origin_count];
inline Counter texture_origins[texture_origin_count][texture_use_count];
inline LONG64 unmeasured{};
inline volatile LONG64 shadow_bytes{};
inline Counter upload_live[upload_creator_count], upload_retained[upload_creator_count];

inline std::uint64_t sampled_shadow_bytes()
{
    return static_cast<std::uint64_t>(InterlockedCompareExchange64(&shadow_bytes, 0, 0));
}

inline Snapshot snapshot(UploadCounts* by_origin = nullptr, TextureCounts* textures = nullptr)
{
    Snapshot result{};
    AcquireSRWLockShared(&lock);
    for (int i = 0; i < category_count; ++i) {
        result.live[i] = {static_cast<std::uint64_t>(live[i].bytes), static_cast<std::uint64_t>(live[i].objects)};
        result.retained[i] = {static_cast<std::uint64_t>(retained[i].bytes), static_cast<std::uint64_t>(retained[i].objects)};
    }
    if (by_origin) {
        for (unsigned i = 0; i < upload_origin_count; ++i)
            (*by_origin)[i] = {static_cast<std::uint64_t>(upload_origins[i].bytes),
                              static_cast<std::uint64_t>(upload_origins[i].objects)};
    }
    if (textures) {
        for (unsigned origin = 0; origin < texture_origin_count; ++origin)
            for (unsigned use = 0; use < texture_use_count; ++use) {
                const auto& count = texture_origins[origin][use];
                (*textures)[origin][use] = {static_cast<std::uint64_t>(count.bytes), static_cast<std::uint64_t>(count.objects)};
            }
    }
    for (int i = 0; i < upload_creator_count; ++i) {
        result.upload_live[i] = {static_cast<std::uint64_t>(upload_live[i].bytes),
                                 static_cast<std::uint64_t>(upload_live[i].objects)};
        result.upload_retained[i] = {static_cast<std::uint64_t>(upload_retained[i].bytes),
                                     static_cast<std::uint64_t>(upload_retained[i].objects)};
    }
    result.unmeasured = static_cast<std::uint64_t>(InterlockedCompareExchange64(&unmeasured, 0, 0));
    ReleaseSRWLockShared(&lock);
    return result;
}

// The desktop object's private-data reference owns this ticket. Guest Release may move it
// to retained while the shim still owns the desktop object. The ticket holds no object reference.
class Ticket final : public IUnknown {
public:
    Ticket(Category category, LONG64 bytes, UINT users, UploadOrigin origin = UploadOrigin::other,
           TextureOrigin texture_origin = TextureOrigin::other, TextureUse texture_use = TextureUse::count,
           bool sampled_shadow = false)
        : category_(category), bytes_(bytes), users_(users), upload_origin_(origin),
          texture_origin_(texture_origin), texture_use_(texture_use), sampled_shadow_(sampled_shadow)
    {
        AcquireSRWLockExclusive(&lock);
        adjust(users_ ? live : retained, 1);
        adjust_upload_origin(1);
        if (sampled_shadow_) InterlockedAdd64(&shadow_bytes, bytes_);
        ReleaseSRWLockExclusive(&lock);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG refs = InterlockedDecrement(&refs_);
        if (!refs) delete this;
        return refs;
    }

    // Read-only identity for the opt-in retire diagnostics (X2W_D3D12_RETIRE_REASONS).
    Category category() const { return category_; }
    LONG64 bytes() const { return bytes_; }

    void begin_use()
    {
        AcquireSRWLockExclusive(&lock);
        if (!users_++) {
            adjust(retained, -1);
            adjust(live, 1);
        }
        ReleaseSRWLockExclusive(&lock);
    }
    void end_use()
    {
        AcquireSRWLockExclusive(&lock);
        if (users_ && !--users_) {
            adjust(live, -1);
            adjust(retained, 1);
        }
        ReleaseSRWLockExclusive(&lock);
    }

private:
    ~Ticket()
    {
        AcquireSRWLockExclusive(&lock);
        adjust(users_ ? live : retained, -1);
        adjust_upload_origin(-1);
        if (sampled_shadow_) InterlockedAdd64(&shadow_bytes, -bytes_);
        ReleaseSRWLockExclusive(&lock);
    }
    void adjust(Counter* counters, LONG64 delta) const
    {
        InterlockedAdd64(&counters[category_].bytes, bytes_ * delta);
        InterlockedAdd64(&counters[category_].objects, delta);
        if (counters == live && texture_use_ != TextureUse::count) {
            auto& counts = texture_origins[static_cast<unsigned>(texture_origin_)][static_cast<unsigned>(texture_use_)];
            counts.bytes += bytes_ * delta;
            counts.objects += delta;
        }
        if (category_ != upload) return;
        Counter* parts = counters == live ? upload_live : upload_retained;
        const bool other_committed_slot = upload_origin_ == UploadOrigin::title_committed &&
            (texture_origin_ == TextureOrigin::slot76 || texture_origin_ == TextureOrigin::slot133);
        const auto creator = other_committed_slot ? upload_other : upload_creator(upload_origin_);
        parts[creator].bytes += bytes_ * delta;
        parts[creator].objects += delta;
    }
    void adjust_upload_origin(LONG64 delta) const
    {
        if (category_ != upload) return;
        auto& counts = upload_origins[static_cast<unsigned>(upload_origin_)];
        counts.bytes += bytes_ * delta;
        counts.objects += delta;
    }
    LONG refs_{1};
    Category category_;
    LONG64 bytes_;
    UINT users_;
    UploadOrigin upload_origin_;
    TextureOrigin texture_origin_;
    TextureUse texture_use_;
    bool sampled_shadow_;
};

inline Ticket* attach(ID3D12Object* object, Category category, UINT64 bytes, UINT users = 1,
                      UploadOrigin origin = UploadOrigin::other, TextureOrigin texture_origin = TextureOrigin::other,
                      TextureUse texture_use = TextureUse::count, bool sampled_shadow = false)
{
    if (!bytes || bytes > INT64_MAX) {
        InterlockedIncrement64(&unmeasured);
        return nullptr;
    }
    constexpr GUID key{0x28213cf4, 0x25cf, 0x42be, {0x80, 0xf1, 0xc5, 0x9e, 0x97, 0xf7, 0x20, 0xd1}};
    auto* ticket = new (std::nothrow) Ticket(category, static_cast<LONG64>(bytes), users, origin, texture_origin,
                                             texture_use, sampled_shadow);
    if (ticket) {
        const HRESULT hr = object->SetPrivateDataInterface(key, ticket);
        ticket->Release();
        if (SUCCEEDED(hr)) return ticket;
    }
    InterlockedIncrement64(&unmeasured);
    return nullptr;
}

// The ticket stored on a live desktop object, with a reference the caller releases, or null.
inline Ticket* ticket_of(ID3D12Object* object)
{
    constexpr GUID key{0x28213cf4, 0x25cf, 0x42be, {0x80, 0xf1, 0xc5, 0x9e, 0x97, 0xf7, 0x20, 0xd1}};
    IUnknown* stored = nullptr;
    UINT size = sizeof(stored);
    if (FAILED(object->GetPrivateData(key, &size, &stored)) || !stored) return nullptr;
    return static_cast<Ticket*>(stored);
}

inline Ticket* resource(ID3D12Device* device, ID3D12Resource* resource, Category category)
{
    if (!enabled()) return nullptr;
    const auto desc = resource->GetDesc();
    return attach(resource, category, device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes);
}

inline Ticket* attach(ID3D12Object* object, Category category, UINT64 bytes, UINT users, UploadCreator creator)
{
    return attach(object, category, bytes, users, upload_origin(creator));
}

inline Ticket* committed(ID3D12Device* device, ID3D12Resource* resource, D3D12_HEAP_TYPE type,
                         UploadOrigin origin = UploadOrigin::other, TextureOrigin texture_origin = TextureOrigin::other,
                         bool sampled_shadow = false)
{
    if (!enabled()) return nullptr;
    const auto desc = resource->GetDesc();
    const auto category = type == D3D12_HEAP_TYPE_UPLOAD ? upload : type == D3D12_HEAP_TYPE_READBACK ? readback :
        desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? buffer : texture;
    TextureUse use = TextureUse::count;
    if (category == texture && type == D3D12_HEAP_TYPE_DEFAULT) {
        constexpr auto writable = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        use = desc.Flags & writable ? TextureUse::rt_ds_uav :
            desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE ? TextureUse::deny_srv : TextureUse::srv;
    }
    return attach(resource, category, device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes, 1, origin, texture_origin,
                  use, sampled_shadow);
}

inline Ticket* committed(ID3D12Device* device, ID3D12Resource* resource, D3D12_HEAP_TYPE type, UploadCreator creator)
{
    return committed(device, resource, type, upload_origin(creator));
}

inline Ticket* backing_heap(ID3D12Heap* object, UINT users = 1)
{
    return enabled() ? attach(object, heap, object->GetDesc().SizeInBytes, users) : nullptr;
}

}
