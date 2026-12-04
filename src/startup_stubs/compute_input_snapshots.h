#pragma once

#include "upload_reservation.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace x2w_startup {

// Per open recording. Allocator holds keep a snapshot immutable after this
// cache is replaced or the list closes. The cache only keeps its CPU identity.
class ComputeInputSnapshots {
public:
    static constexpr std::size_t max_bytes = 4096;
    enum Status { staged, reused, unreadable, unavailable };
    struct Result {
        UploadReservation slice;
        Status status;
    };

    template<class Read, class Reserve, class Hold>
    static Result stage(ComputeInputSnapshots* recording, const void* owner, std::uint64_t address, std::size_t bytes,
                        Read read, Reserve reserve, Hold hold)
    {
        if (!bytes || bytes > max_bytes) return {{}, unavailable};
        std::array<unsigned char, max_bytes> current;
        if (!read(current.data(), address, bytes)) return {{}, unreadable};

        Entry* previous = nullptr;
        if (recording && owner) {
            for (auto& entry : recording->entries_) {
                if (entry.owner != owner || entry.address != address || entry.bytes != bytes) continue;
                if (std::memcmp(entry.content.data(), current.data(), bytes) == 0 && hold(entry.slice))
                    return {entry.slice, reused};
                previous = &entry;
                break;
            }
        }
        const auto slice = reserve(bytes);
        if (!slice) return {{}, unavailable};
        std::memcpy(slice.mapped, current.data(), bytes);
        if (recording && owner) {
            if (!previous) {
                previous = &recording->entries_[recording->next_];
                recording->next_ = (recording->next_ + 1) % recording->entries_.size();
            }
            previous->owner = owner;
            previous->address = address;
            previous->bytes = bytes;
            previous->slice = slice;
            std::memcpy(previous->content.data(), current.data(), bytes);
        }
        return {slice, staged};
    }

private:
    struct Entry {
        const void* owner{};
        std::uint64_t address{};
        std::size_t bytes{};
        UploadReservation slice;
        std::array<unsigned char, max_bytes> content;
    };
    std::array<Entry, 8> entries_{};
    std::size_t next_ = 0;
};

} // namespace x2w_startup
