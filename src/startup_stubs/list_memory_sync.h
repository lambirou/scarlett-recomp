#pragma once

#include <cstdint>

namespace x2w_startup {

// The newer command-list ABI inserts two slots before ExecuteIndirect.
inline constexpr int list_write32_slot = 71;
inline constexpr int list_write64_slot = 72;
inline constexpr int list_wait32_slot = 73;
inline constexpr int list_wait64_slot = 74;

enum class MemoryComparison : std::uint32_t {
    always, never, less, equal, less_equal, greater, not_equal, greater_equal,
};

enum class MemoryWrite : std::uint32_t { literal, gpu_timestamp, system_timestamp, unknown };

constexpr MemoryWrite memory_write_kind(bool wide, std::uint32_t flags) noexcept
{
    switch (flags) {
    case 0: return MemoryWrite::literal;
    case 1: return wide ? MemoryWrite::gpu_timestamp : MemoryWrite::unknown;
    case 2: return wide ? MemoryWrite::system_timestamp : MemoryWrite::unknown;
    default: return MemoryWrite::unknown;
    }
}

// Clock calibration pairs native queue ticks with raw QPC ticks. Subtract
// the GPU base before converting so the absolute GPU counter loses no bits.
inline std::uint64_t memory_system_timestamp(std::uint64_t gpu, std::uint64_t gpu_base,
                                             std::uint64_t qpc_base, std::uint64_t gpu_frequency,
                                             std::uint64_t qpc_frequency) noexcept
{
    if (!gpu_frequency || !qpc_frequency) return 0;
    const auto difference = gpu >= gpu_base ? gpu - gpu_base : gpu_base - gpu;
    const double ticks = static_cast<double>(difference) * static_cast<double>(qpc_frequency) /
                         static_cast<double>(gpu_frequency);
    if (ticks >= static_cast<double>(UINT64_MAX)) return 0;
    const auto offset = static_cast<std::uint64_t>(ticks);
    if (gpu >= gpu_base) return offset <= UINT64_MAX - qpc_base ? qpc_base + offset : 0;
    return offset <= qpc_base ? qpc_base - offset : 0;
}

constexpr bool memory_comparison_valid(std::uint32_t comparison) noexcept
{
    return comparison <= static_cast<std::uint32_t>(MemoryComparison::greater_equal);
}

constexpr bool memory_wait_met(bool wide, MemoryComparison comparison, std::uint64_t actual, std::uint64_t expected) noexcept
{
    if (!wide) {
        actual = static_cast<std::uint32_t>(actual);
        expected = static_cast<std::uint32_t>(expected);
    }
    switch (comparison) {
    case MemoryComparison::always: return true;
    case MemoryComparison::never: return false;
    case MemoryComparison::less: return actual < expected;
    case MemoryComparison::equal: return actual == expected;
    case MemoryComparison::less_equal: return actual <= expected;
    case MemoryComparison::greater: return actual > expected;
    case MemoryComparison::not_equal: return actual != expected;
    case MemoryComparison::greater_equal: return actual >= expected;
    }
    return false;
}

// A whole desktop list can be gated before or after it. These flags make a
// marker that needs an actual list split distinguishable from those cases.
struct MemorySyncBoundary {
    bool commands = false;
    const char* refusal = nullptr;

    void command() noexcept { commands = true; }
    void refuse(const char* why) noexcept
    {
        if (!refusal) refusal = why;
    }
};

} // namespace x2w_startup
