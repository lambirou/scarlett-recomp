#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace x2w_startup {

// Optional texture streaming must leave room for render targets and other
// allocations that a command list cannot defer.
struct TextureStagingBudget {
    using Bytes = std::uint64_t;
    static constexpr Bytes mib = Bytes{1} << 20;
    struct Segment { Bytes used = 0, budget = 0; };

    void begin_frame(Segment local, Segment shared, std::optional<Bytes> commit_available, Bytes commit_limit,
                     Bytes local_reserve = 0, unsigned material_slots = 0)
    {
        local_room = segment_room(local);
        if (local_room) *local_room = above(*local_room, local_reserve);
        shared_room = segment_room(shared);
        const Bytes commit_reserve = (std::min)(2048 * mib, commit_limit / 16);
        commit_room = commit_available ? std::optional<Bytes>(above(*commit_available, commit_reserve)) : std::nullopt;
        staging_room = 32 * mib;
        candidates = 64;
        // Keep capacity inside the shared frame limits for the observed material's texture slots.
        material_candidates = (std::min)(material_slots, 4u);
        material_room = material_candidates * mib;
    }

    const char* wait_reason(Bytes upload, Bytes backing, Bytes priority_room = 0, bool material = false) const
    {
        // An upload to an existing texture consumes staging and commit, but does not grow local backing.
        if (local_room && backing > *local_room && backing > priority_room)
            return "heap texture waits for local GPU budget";
        if (shared_room && upload > *shared_room) return "heap texture waits for shared GPU budget";
        if (commit_room && (upload > *commit_room || backing > *commit_room - upload))
            return "heap texture waits for host commit";
        if (!candidates || upload > staging_room) return "heap texture waits for the frame staging budget";
        if (!material && (candidates == material_candidates || upload > staging_room - material_room))
            return "heap texture waits for the frame staging budget reserved for material feedback";
        return nullptr;
    }

    const char* admit(Bytes upload, Bytes backing, Bytes priority_room = 0, bool material = false)
    {
        if (const char* reason = wait_reason(upload, backing, priority_room, material)) return reason;
        if (local_room) *local_room = above(*local_room, backing);
        if (shared_room) *shared_room -= upload;
        if (commit_room) *commit_room -= upload + backing;
        staging_room -= upload;
        --candidates;
        if (material) {
            material_room = above(material_room, upload);
            if (material_candidates && --material_candidates == 0) material_room = 0;
        }
        return nullptr;
    }

private:
    static Bytes above(Bytes amount, Bytes reserve) { return amount > reserve ? amount - reserve : 0; }

    static std::optional<Bytes> segment_room(Segment segment)
    {
        if (!segment.budget) return std::nullopt;  // unavailable, e.g. non-local on UMA
        const Bytes reserve = (std::min)(segment.budget / 10, (std::max)(768 * mib, segment.budget / 20));
        return above(segment.budget - reserve, segment.used);
    }

    std::optional<Bytes> local_room, shared_room, commit_room;
    Bytes staging_room = 0, material_room = 0;
    unsigned candidates = 0, material_candidates = 0;
};

}  // namespace x2w_startup
