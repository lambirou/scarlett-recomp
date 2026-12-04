#pragma once

#include "shader_heap_pages.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace x2w_startup {

template <class Record>
class TextureSlotMap {
public:
    explicit TextureSlotMap(const Record& null_record) : null_record_(null_record) {}

    // The descriptor walk visits the logical slots in increasing order.
    void append(unsigned slot, const Record& record) { entries_.emplace_back(slot, record); }

    bool operator==(const TextureSlotMap& other) const
    {
        return null_record_ == other.null_record_ && entries_ == other.entries_;
    }

    std::size_t bytes() const
    {
        return (entries_.empty() ? 1 : static_cast<std::size_t>(entries_.back().first) + 2) * sizeof(Record);
    }

    // Record zero is the typed null for a request beyond the bound SRV.
    void write(Record* out) const
    {
        std::fill_n(out, bytes() / sizeof(Record), null_record_);
        for (const auto& [slot, record] : entries_) out[slot + 1] = record;
    }

private:
    Record null_record_;
    std::vector<std::pair<unsigned, Record>> entries_;
};

// A directory of DWORD offsets, followed by pages of two-DWORD records. The
// first page always holds the typed nulls for the pixel shader's two columns.
class PagedPixelTextureSlotMap {
public:
    using Record = std::array<unsigned, 2>;

    explicit PagedPixelTextureSlotMap(const Record& null_record)
        : null_record_(null_record), words_(x2w::raw_heap_directory_words, x2w::raw_heap_directory_words)
    {
        add_null_page();
    }

    void append(unsigned slot, const Record& record)
    {
        assert(slot < x2w::raw_heap_slot_count);
        const auto directory = slot >> x2w::raw_heap_page_shift;
        if (words_[directory] == x2w::raw_heap_directory_words) {
            const auto offset = static_cast<unsigned>(words_.size());
            add_null_page();
            words_[directory] = offset;
        }
        const auto at = words_[directory] + (slot & (page_slots - 1)) * record.size();
        std::copy(record.begin(), record.end(), words_.begin() + at);
    }

    std::size_t bytes() const { return words_.size() * sizeof(words_[0]); }
    const unsigned* data() const { return words_.data(); }
    bool operator==(const PagedPixelTextureSlotMap& other) const { return words_ == other.words_; }

private:
    static constexpr unsigned page_slots = 1u << x2w::raw_heap_page_shift;

    void add_null_page()
    {
        const auto first = words_.size();
        words_.resize(first + page_slots * null_record_.size());
        for (auto at = first; at < words_.size(); at += null_record_.size())
            std::copy(null_record_.begin(), null_record_.end(), words_.begin() + at);
    }

    Record null_record_;
    std::vector<unsigned> words_;
};

// Each present page has eight pairs of a 32-slot occupancy mask and a
// DWORD offset to its packed records. Absent slots share the typed null.
template <unsigned RecordWords>
class SparseTextureSlotMap {
public:
    using Record = std::array<unsigned, RecordWords>;

    explicit SparseTextureSlotMap(const Record& null_record)
        : words_(x2w::raw_heap_directory_words, x2w::raw_heap_directory_words)
    {
        words_.resize(x2w::mesh_heap_null_record);
        words_.insert(words_.end(), null_record.begin(), null_record.end());
    }

    void append(unsigned slot, const Record& record)
    {
        assert(slot < x2w::raw_heap_slot_count);
        const auto directory = slot >> x2w::raw_heap_page_shift;
        if (words_[directory] == x2w::raw_heap_directory_words) {
            words_[directory] = static_cast<unsigned>(words_.size());
            words_.resize(words_.size() + x2w::mesh_heap_blocks_per_page * x2w::mesh_heap_block_words);
            ++populated_pages_;
        }
        const auto block = (slot >> x2w::mesh_heap_block_shift) & (x2w::mesh_heap_blocks_per_page - 1);
        const auto at = words_[directory] + block * x2w::mesh_heap_block_words;
        const auto bit = 1u << (slot & ((1u << x2w::mesh_heap_block_shift) - 1));
        assert(words_[at] < bit);  // The descriptor walk appends in slot order.
        if (!words_[at]) words_[at + 1] = static_cast<unsigned>(words_.size());
        words_[at] |= bit;
        words_.insert(words_.end(), record.begin(), record.end());
    }

    std::size_t bytes() const { return words_.size() * sizeof(words_[0]); }
    const unsigned* data() const { return words_.data(); }
    unsigned populated_pages() const { return populated_pages_; }
    bool operator==(const SparseTextureSlotMap& other) const { return words_ == other.words_; }

private:
    std::vector<unsigned> words_;
    unsigned populated_pages_ = 0;
};

using SparseMeshTextureSlotMap = SparseTextureSlotMap<x2w::mesh_heap_record_words>;
using SparsePixelTextureSlotMap = SparseTextureSlotMap<2>;

// Uploads are immutable and the caller retains the returned backing until
// its recording retires. Dropping a cache entry never overwrites an upload.
template <class Map, class Backing>
class TextureSlotMapCache {
public:
    template <class Upload>
    Backing get(const void* device, Map& map, Upload upload, bool& reused)
    {
        return get(device, map, upload, reused, [](const Backing&) { return true; });
    }

    template <class Upload, class Retain>
    Backing get(const void* device, Map& map, Upload upload, bool& reused, Retain retain)
    {
        reused = false;
        if (device != device_) {
            for (auto& entry : entries_) entry.reset();
            bytes_ = 0;
            device_ = device;
        }
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (*it && (*it)->map == map) {
                if (!retain((*it)->backing)) {
                    discard(*it);
                    break;
                }
                reused = true;
                std::rotate(entries_.begin(), it, it + 1);
                return entries_.front()->backing;
            }
        }
        auto backing = upload(map);
        constexpr std::size_t limit = 16u << 20;
        const auto size = map.bytes();
        if (!backing || size > limit) return backing;
        if (entries_.back()) discard(entries_.back());
        for (auto it = entries_.rbegin(); bytes_ + size > limit; ++it)
            if (*it) discard(*it);
        std::rotate(entries_.begin(), entries_.end() - 1, entries_.end());
        entries_.front().emplace(Entry{std::move(map), backing});
        bytes_ += size;
        return backing;
    }

private:
    struct Entry { Map map; Backing backing; };
    void discard(std::optional<Entry>& entry)
    {
        bytes_ -= entry->map.bytes();
        entry.reset();
    }
    const void* device_ = nullptr;
    std::size_t bytes_ = 0;
    std::array<std::optional<Entry>, 4> entries_{};
};

}  // namespace x2w_startup
