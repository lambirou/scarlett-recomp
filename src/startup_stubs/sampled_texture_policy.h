#pragma once

#include <algorithm>
#include <cstdint>

namespace x2w_startup {

struct SampledTextureRoom {
    using Bytes = std::uint64_t;
    static constexpr Bytes mib = Bytes{1} << 20;

    Bytes reserve(Bytes local_budget, Bytes writable_bytes, Bytes shadow_bytes, Bytes now_ms)
    {
        constexpr Bytes step = 64 * mib;
        if (writable_bytes > previous_targets && writable_bytes - previous_targets >= step) {
            previous_targets = writable_bytes;
            target_growth_at = now_ms;
        } else if (previous_targets > writable_bytes && previous_targets - writable_bytes >= step) {
            previous_targets = writable_bytes;
        }
        const Bytes target_goal = (std::min)(3072 * mib, local_budget / 2);
        const Bytes targets = writable_bytes >= target_goal / 2 && now_ms - target_growth_at >= 20000
            ? 0 : difference(target_goal, writable_bytes);
        const Bytes shadows = difference((std::min)(1024 * mib, local_budget / 8), shadow_bytes);
        return targets + shadows;
    }

    static Bytes difference(Bytes left, Bytes right) { return left > right ? left - right : 0; }

private:
    Bytes previous_targets{};
    Bytes target_growth_at{};
};

// Pool positions advance only after both resource creation and ownership attachment succeed.
// A block can be destroyed as a whole when its last live placement retires.
struct SampledTextureBlockSpace {
    using Bytes = SampledTextureRoom::Bytes;
    static constexpr Bytes capacity = 64 * SampledTextureRoom::mib;
    static constexpr Bytes unavailable = UINT64_MAX;
    Bytes cursor{};

    Bytes next(Bytes bytes, Bytes alignment) const
    {
        if (!bytes || !alignment || (alignment & (alignment - 1)) || alignment > capacity) return unavailable;
        const Bytes offset = (cursor + alignment - 1) & ~(alignment - 1);
        return offset <= capacity && bytes <= capacity - offset ? offset : unavailable;
    }

    void placed(Bytes offset, Bytes bytes) { cursor = offset + bytes; }
};

}  // namespace x2w_startup
