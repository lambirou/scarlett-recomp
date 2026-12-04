#pragma once

#include "local_log.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace x2w_startup {

struct RawHeapSyncStats {
    unsigned scanned_slots{};
    std::uint64_t compared_bytes{};
};

struct RawHeapMapIdentity {
    const void* backing{};
    std::uint64_t offset{}, generation{};
    std::size_t bytes{};

    bool operator==(const RawHeapMapIdentity& other) const
    {
        return backing == other.backing && offset == other.offset && generation == other.generation && bytes == other.bytes;
    }
};

enum class RawHeapDiagnostic { none, incremental, full };

inline RawHeapDiagnostic raw_heap_diagnostic()
{
    static const auto mode = [] {
        char value[16]{};
        const DWORD n = GetEnvironmentVariableA("X2W_DIAG_RAW_HEAP_SYNC", value, sizeof(value));
        if (n && n < sizeof(value) && std::strcmp(value, "full") == 0) return RawHeapDiagnostic::full;
        return n == 1 && value[0] == '1' ? RawHeapDiagnostic::incremental : RawHeapDiagnostic::none;
    }();
    return mode;
}

// Synchronizes the title's descriptor bytes. The recording resolves live
// ownership and prepares its own backing and output selection separately.
class ComputeRawHeapCache {
public:
    static constexpr unsigned chunk_slots = 256;
    static constexpr unsigned record_words = 8;
    static constexpr unsigned max_stride = 64;
    enum Kind : unsigned { raw_buffer = 1, image = 2 };
    using Classify = unsigned (*)(const std::uint32_t*);
    using ChunkBytes = std::array<std::uint32_t, chunk_slots * max_stride / sizeof(std::uint32_t)>;
    struct Record {
        unsigned slot, kinds;
        std::array<std::uint32_t, record_words> words;
    };
    using Chunk = std::vector<Record>;
    using Snapshot = std::vector<std::shared_ptr<const Chunk>>;

    ComputeRawHeapCache(std::uintptr_t base, unsigned slots, unsigned stride, bool write_watch, Classify classify)
        : base_(base), slots_(slots), stride_(stride), classify_(classify), write_watch_(write_watch) {}

    bool matches(std::uintptr_t base, unsigned slots, unsigned stride) const
    {
        return base == base_ && slots == slots_ && stride == stride_ &&
            stride >= record_words * sizeof(std::uint32_t) && stride <= max_stride && stride % sizeof(std::uint32_t) == 0;
    }

    bool sync(Snapshot& snapshot, RawHeapSyncStats& stats, bool& tracked)
    {
        std::lock_guard lock(mutex_);
        const std::size_t bytes = std::size_t{slots_} * stride_;
        const std::size_t chunk_size = chunk_slots * stride_;
        const unsigned count = (slots_ + chunk_slots - 1) / chunk_slots;
        const bool warm = std::exchange(valid_, false);
        if (write_watch_) {
            if (written_.empty()) {
                SYSTEM_INFO system{};
                GetSystemInfo(&system);
                granularity_ = system.dwPageSize;
                dirty_.resize(count);
                written_.resize((bytes + granularity_ - 1) / granularity_);
            }
            ULONG_PTR n = written_.size();
            ULONG granularity = 0;
            write_watch_ = GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(base_), bytes,
                                         written_.data(), &n, &granularity) == 0 && granularity == granularity_;
            if (write_watch_ && warm) {
                std::fill(dirty_.begin(), dirty_.end(), false);
                for (ULONG_PTR i = 0; i < n; ++i) {
                    const auto at = reinterpret_cast<std::uintptr_t>(written_[i]) - base_;
                    if (at >= bytes) continue;
                    const auto last = (std::min)(at + granularity - 1, bytes - 1);
                    for (std::size_t chunk = at / chunk_size; chunk <= last / chunk_size; ++chunk)
                        dirty_[chunk] = true;
                }
            }
        }
        tracked = write_watch_;
        const bool compare = !write_watch_ && warm && !previous_.empty();
        if (!write_watch_ && previous_.empty()) previous_.resize(count);

        static constexpr ChunkBytes zero{};
        ChunkBytes data;
        for (unsigned chunk = 0; chunk < count; ++chunk) {
            if (warm && write_watch_ && !dirty_[chunk]) continue;
            const unsigned start = chunk * chunk_slots;
            const unsigned entries = (std::min)(slots_ - start, chunk_slots);
            const std::size_t offset = std::size_t{start} * stride_;
            const std::size_t size = entries * stride_;
            const auto* source = reinterpret_cast<const void*>(base_ + offset);
            if (compare) {
                stats.compared_bytes += size;
                const auto& previous = previous_[chunk];
                const void* saved = previous ? previous.get() : static_cast<const void*>(zero.data());
                const auto change = compare_bytes(saved, source, size);
                if (change == ByteComparison::unreadable) return false;
                if (change == ByteComparison::equal) continue;
            }
            if (!x2w_local::guarded_memcpy(data.data(), source, size, true)) return false;
            if (!write_watch_) {
                auto& previous = previous_[chunk];
                // Keep a single zero block for sparse caller-owned heaps.
                if (std::memcmp(zero.data(), data.data(), size) == 0) {
                    previous.reset();
                } else {
                    if (!previous) previous = std::make_unique<unsigned char[]>(size);
                    std::memcpy(previous.get(), data.data(), size);
                }
            }
            stats.scanned_slots += entries;

            Chunk records;
            for (unsigned i = 0; i < entries; ++i) {
                const auto* words = data.data() + i * (stride_ / sizeof(std::uint32_t));
                const unsigned kinds = classify_(words);
                if (!kinds) continue;
                auto& entry = records.emplace_back();
                entry.slot = start + i;
                entry.kinds = kinds;
                std::copy_n(words, record_words, entry.words.begin());
            }
            if (records.empty()) chunks_.erase(chunk);
            else chunks_[chunk] = std::make_shared<Chunk>(std::move(records));
        }
        snapshot.reserve(chunks_.size());
        for (const auto& [index, records] : chunks_) snapshot.push_back(records);
        valid_ = true;
        return true;
    }

private:
    enum class ByteComparison { equal, different, unreadable };
    static ByteComparison compare_bytes(const void* saved, const void* title, std::size_t bytes) noexcept
    {
#ifdef _MSC_VER
        __try {
            return std::memcmp(saved, title, bytes) == 0 ? ByteComparison::equal : ByteComparison::different;
        } __except(EXCEPTION_EXECUTE_HANDLER) {
            x2w_local::forget_mapped_spans();
            return ByteComparison::unreadable;
        }
#else
        if (!x2w_local::readable(title, bytes)) return ByteComparison::unreadable;
        return std::memcmp(saved, title, bytes) == 0 ? ByteComparison::equal : ByteComparison::different;
#endif
    }

    const std::uintptr_t base_;
    const unsigned slots_, stride_;
    const Classify classify_;
    std::mutex mutex_;
    bool valid_{};
    bool write_watch_;
    ULONG granularity_{};
    std::vector<void*> written_;
    std::vector<bool> dirty_;
    std::vector<std::unique_ptr<unsigned char[]>> previous_;
    std::map<unsigned, std::shared_ptr<const Chunk>> chunks_;
};

} // namespace x2w_startup
