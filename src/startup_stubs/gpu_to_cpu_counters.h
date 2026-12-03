#pragma once

// GPU-to-CPU census snapshot (#3676 item f). Counts only: a Map on a READBACK heap, forwarded
// copies and resolves whose destination has title memory, all refused copy or resolve calls whose
// destination has title memory, and a fixed operation-by-cause census of every refused copy or
// query resolve. No D3D12 types, so a host without the Windows SDK can compile the lines and the
// heap-type check.

#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace x2w_startup {

// D3D12_HEAP_TYPE. d3d12_xs_device.cpp static_asserts these against the SDK enum.
constexpr int gpu_to_cpu_heap_default = 1;
constexpr int gpu_to_cpu_heap_upload = 2;
constexpr int gpu_to_cpu_heap_readback = 3;

// The operations that keep a GPU-to-CPU refusal census. Keep this order stable for snapshots.
enum class GpuToCpuOperation : int {
    copy_buffer_region = 0,
    copy_resource,
    copy_texture_region,
    resolve_subresource,
    resolve_query_data,
    count
};

// Every refusal reason the five operations can return. The first block mirrors CopyRefusal's names,
// so list_copy.inl can keep one explicit mapping for the shared reasons. Causes after
// title_backed_source belong to CopyTextureRegion or ResolveQueryData.
enum class GpuToCpuRefusalCause : int {
    unresolved = 0,
    same_resource,
    not_buffer,
    not_texture,
    dimension_mismatch,
    size_mismatch,
    format_mismatch,
    sample_mismatch,
    bad_subresource,
    source_not_multisampled,
    destination_multisampled,
    bad_format,
    zero_size,
    range_overflow,
    heap_direction,
    initial_state,
    title_backed_source,
    buffer_to_buffer,
    bad_box,
    source_overflow,
    dest_overflow,
    bad_pitch,
    bad_offset,
    footprint_overflow,
    bad_alignment,
    partial_multisample,
    partial_depth_stencil,
    unknown_resource,
    planar_unsupported,
    bad_heap,
    stale_source,
    query_not_ended,
    destination_has_title_memory,
    destination_not_readback,
    other,
    count
};

constexpr int gpu_to_cpu_operation_count = static_cast<int>(GpuToCpuOperation::count);
constexpr int gpu_to_cpu_refusal_cause_count = static_cast<int>(GpuToCpuRefusalCause::count);

struct GpuToCpuCounts {
    long long map_readback = 0;
    long long copy_dest_title = 0;
    long long resolve_dest_title = 0;
    long long dest_title_refusals = 0;
    long long dest_title_query_refusals = 0;
};

struct GpuToCpuRefusalCounts {
    long long refusals[gpu_to_cpu_operation_count][gpu_to_cpu_refusal_cause_count] = {};
};

inline bool gpu_to_cpu_map_is_readback(int heap_type)
{
    return heap_type == gpu_to_cpu_heap_readback;
}

inline const char* gpu_to_cpu_operation_name(GpuToCpuOperation operation)
{
    switch (operation) {
    case GpuToCpuOperation::copy_buffer_region: return "CopyBufferRegion";
    case GpuToCpuOperation::copy_resource: return "CopyResource";
    case GpuToCpuOperation::copy_texture_region: return "CopyTextureRegion";
    case GpuToCpuOperation::resolve_subresource: return "ResolveSubresource";
    case GpuToCpuOperation::resolve_query_data: return "ResolveQueryData";
    case GpuToCpuOperation::count: break;
    }
    return "unknown";
}

inline const char* gpu_to_cpu_refusal_cause_name(GpuToCpuRefusalCause cause)
{
    switch (cause) {
    case GpuToCpuRefusalCause::unresolved: return "unresolved";
    case GpuToCpuRefusalCause::same_resource: return "same_resource";
    case GpuToCpuRefusalCause::not_buffer: return "not_buffer";
    case GpuToCpuRefusalCause::not_texture: return "not_texture";
    case GpuToCpuRefusalCause::dimension_mismatch: return "dimension_mismatch";
    case GpuToCpuRefusalCause::size_mismatch: return "size_mismatch";
    case GpuToCpuRefusalCause::format_mismatch: return "format_mismatch";
    case GpuToCpuRefusalCause::sample_mismatch: return "sample_mismatch";
    case GpuToCpuRefusalCause::bad_subresource: return "bad_subresource";
    case GpuToCpuRefusalCause::source_not_multisampled: return "source_not_multisampled";
    case GpuToCpuRefusalCause::destination_multisampled: return "destination_multisampled";
    case GpuToCpuRefusalCause::bad_format: return "bad_format";
    case GpuToCpuRefusalCause::zero_size: return "zero_size";
    case GpuToCpuRefusalCause::range_overflow: return "range_overflow";
    case GpuToCpuRefusalCause::heap_direction: return "heap_direction";
    case GpuToCpuRefusalCause::initial_state: return "initial_state";
    case GpuToCpuRefusalCause::title_backed_source: return "title_backed_source";
    case GpuToCpuRefusalCause::buffer_to_buffer: return "buffer_to_buffer";
    case GpuToCpuRefusalCause::bad_box: return "bad_box";
    case GpuToCpuRefusalCause::source_overflow: return "source_overflow";
    case GpuToCpuRefusalCause::dest_overflow: return "dest_overflow";
    case GpuToCpuRefusalCause::bad_pitch: return "bad_pitch";
    case GpuToCpuRefusalCause::bad_offset: return "bad_offset";
    case GpuToCpuRefusalCause::footprint_overflow: return "footprint_overflow";
    case GpuToCpuRefusalCause::bad_alignment: return "bad_alignment";
    case GpuToCpuRefusalCause::partial_multisample: return "partial_multisample";
    case GpuToCpuRefusalCause::partial_depth_stencil: return "partial_depth_stencil";
    case GpuToCpuRefusalCause::unknown_resource: return "unknown_resource";
    case GpuToCpuRefusalCause::planar_unsupported: return "planar_unsupported";
    case GpuToCpuRefusalCause::bad_heap: return "bad_heap";
    case GpuToCpuRefusalCause::stale_source: return "stale_source";
    case GpuToCpuRefusalCause::query_not_ended: return "query_not_ended";
    case GpuToCpuRefusalCause::destination_has_title_memory: return "destination_has_title_memory";
    case GpuToCpuRefusalCause::destination_not_readback: return "destination_not_readback";
    case GpuToCpuRefusalCause::other: return "other";
    case GpuToCpuRefusalCause::count: break;
    }
    return "unknown";
}

// dest_title_refusals counts every refused copy or resolve whose destination has title memory.
// dest_title_query_refusals is the subset refused because ResolveQueryData cannot write title memory.
inline void gpu_to_cpu_line(const GpuToCpuCounts& counts, char* out, std::size_t size)
{
    if (!out || size == 0) return;
    const int wrote = std::snprintf(
        out, size,
        "x2w-d3d12 gpu-to-cpu: map_readback %lld, copy_dest_title %lld, resolve_dest_title %lld, "
        "dest_title_refusals %lld, dest_title_query_refusals %lld",
        counts.map_readback, counts.copy_dest_title, counts.resolve_dest_title, counts.dest_title_refusals,
        counts.dest_title_query_refusals);
    if (wrote < 0) out[0] = 0;
}

inline void gpu_to_cpu_append(char* out, std::size_t size, std::size_t& offset, const char* format, ...)
{
    if (!out || size == 0 || offset >= size) return;
    va_list args;
    va_start(args, format);
    const int wrote = std::vsnprintf(out + offset, size - offset, format, args);
    va_end(args);
    if (wrote < 0) {
        out[offset] = 0;
        return;
    }
    const std::size_t room = size - offset - 1;
    offset += static_cast<std::size_t>(wrote) < room ? static_cast<std::size_t>(wrote) : room;
    out[offset] = 0;
}

// Non-zero operation and cause totals, for the heartbeat. The matrix is fixed-size; this line only
// reports buckets that moved, including source-caused refusals whose destination happens to have
// title memory. A short buffer ends at a NUL rather than growing a diagnostic string.
inline void gpu_to_cpu_refusal_line(const GpuToCpuRefusalCounts& counts, char* out, std::size_t size)
{
    if (!out || size == 0) return;
    std::snprintf(out, size, "x2w-d3d12 gpu-to-cpu refusals:");
    std::size_t offset = std::strlen(out);
    bool any_operation = false;
    for (int operation = 0; operation < gpu_to_cpu_operation_count; ++operation) {
        long long total = 0;
        for (int cause = 0; cause < gpu_to_cpu_refusal_cause_count; ++cause) total += counts.refusals[operation][cause];
        if (!total) continue;
        any_operation = true;
        gpu_to_cpu_append(out, size, offset, " %s %lld (",
                         gpu_to_cpu_operation_name(static_cast<GpuToCpuOperation>(operation)), total);
        bool any_cause = false;
        for (int cause = 0; cause < gpu_to_cpu_refusal_cause_count; ++cause) {
            const long long value = counts.refusals[operation][cause];
            if (!value) continue;
            gpu_to_cpu_append(out, size, offset, "%s%s %lld", any_cause ? ", " : "",
                             gpu_to_cpu_refusal_cause_name(static_cast<GpuToCpuRefusalCause>(cause)), value);
            any_cause = true;
        }
        gpu_to_cpu_append(out, size, offset, ")");
    }
    if (!any_operation) std::snprintf(out, size, "x2w-d3d12 gpu-to-cpu refusals: none");
}

}  // namespace x2w_startup
