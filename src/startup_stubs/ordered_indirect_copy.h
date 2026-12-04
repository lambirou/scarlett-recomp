#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace x2w_startup {

// Tracking begins while a list records, before its submitting queue is
// known. A borrowed range names the exact earlier submission it observed.
// At submit that same generation must still cover the range and be ordered
// by a shared queue or by a completed producer fence.
template<class List, class Resource, class Queue, class Completion>
class OrderedIndirectCopy {
    struct Span { std::uint64_t begin, end; };
    struct Source {
        std::uint64_t submission;
        List recording;
        Queue queue;
        Completion completion;
    };
    struct Range {
        Span span;
        bool copied;
        std::shared_ptr<const Source> producer;
    };
    struct Requirement {
        Resource resource;
        Span span;
        std::uint64_t submission;
        List recording;
    };
    using Ranges = std::vector<Range>;
    using Resources = std::unordered_map<Resource, Ranges>;
    struct Fragment {
        Resources writes;
        std::vector<Requirement> reads;
    };
    struct Recording {
        Resources writes;
        Fragment active;
        std::vector<Fragment> earlier;
    };

public:
    void record(List list, Resource resource, std::uint64_t offset, std::uint64_t bytes, bool copied)
    {
        if (!resource || !valid(offset, bytes)) return;
        std::lock_guard guard(mutex_);
        if (failed_) return;
        try {
            auto& recording = recordings_[list];
            replace(recording.writes[resource], {{offset, offset + bytes}, copied, {}});
            if (!recording.earlier.empty())
                replace(recording.active.writes[resource], {{offset, offset + bytes}, copied, {}});
        } catch (const std::bad_alloc&) {
            failed_ = true;
        }
    }

    // When proof spans several copies, keep each required part separately.
    // Later operations in this same list cannot change an earlier use's proof.
    bool require(List list, Resource resource, std::uint64_t offset, std::uint64_t bytes)
    {
        if (!resource || !valid(offset, bytes)) return false;
        std::lock_guard guard(mutex_);
        if (failed_) return false;
        try {
            const auto found = recordings_.find(list);
            const auto* local = found == recordings_.end() ? nullptr : ranges_of(found->second.writes, resource);
            const auto* committed = ranges_of(committed_, resource);
            if (!local && !committed) return false;
            std::vector<Requirement> proof;
            const auto end = offset + bytes;
            while (offset < end) {
                const auto* pending = first_after(local, offset);
                if (pending && pending->span.begin <= offset) {
                    if (!pending->copied) return false;
                    offset = pending->span.end;
                    continue;
                }
                const auto* earlier = first_after(committed, offset);
                if (!earlier || earlier->span.begin > offset || !earlier->producer) return false;
                const auto next = (std::min)({end, earlier->span.end, pending ? pending->span.begin : end});
                proof.push_back({resource, {offset, next}, earlier->producer->submission, earlier->producer->recording});
                offset = next;
            }
            if (!proof.empty()) {
                auto& reads = recordings_[list].active.reads;
                reads.insert(reads.end(), proof.begin(), proof.end());
            }
        } catch (const std::bad_alloc&) {
            failed_ = true;
            return false;
        }
        return true;
    }

    bool has_requirements(List list)
    {
        std::lock_guard guard(mutex_);
        const auto recording = recordings_.find(list);
        if (recording == recordings_.end()) return false;
        const auto& r = recording->second;
        return !r.active.reads.empty() || std::any_of(r.earlier.begin(), r.earlier.end(), [](const auto& part) {
            return !part.reads.empty();
        });
    }

    bool has_requirements_for(List list, Resource resource)
    {
        std::lock_guard guard(mutex_);
        if (failed_) return true;
        const auto recording = recordings_.find(list);
        if (recording == recordings_.end()) return false;
        const auto reads_resource = [resource](const Fragment& fragment) {
            return std::any_of(fragment.reads.begin(), fragment.reads.end(), [resource](const Requirement& read) {
                return read.resource == resource;
            });
        };
        const auto& r = recording->second;
        return reads_resource(r.active) || std::any_of(r.earlier.begin(), r.earlier.end(), reads_resource);
    }

    bool cut(List list)
    {
        std::lock_guard guard(mutex_);
        if (failed_) return false;
        try {
            auto& recording = recordings_[list];
            if (recording.earlier.empty()) recording.active.writes = recording.writes;
            recording.earlier.push_back(std::move(recording.active));
            recording.active = {};
            return true;
        } catch (const std::bad_alloc&) {
            failed_ = true;
            return false;
        }
    }

    template<class Completed>
    bool valid_for_queue(List list, Queue queue, Completed completed, std::size_t part = 0)
    {
        std::lock_guard guard(mutex_);
        const auto it = recordings_.find(list);
        if (it == recordings_.end()) return true;
        const auto& recording = it->second;
        if (part > recording.earlier.size()) return false;
        const auto& fragment = part == recording.earlier.size() ? recording.active : recording.earlier[part];
        if (fragment.reads.empty()) return true;
        if (failed_) return false;
        for (const auto& read : fragment.reads) {
            const auto* ranges = ranges_of(committed_, read.resource);
            auto offset = read.span.begin;
            while (offset < read.span.end) {
                const auto* range = first_after(ranges, offset);
                if (!range || range->span.begin > offset || !range->producer) return false;
                const auto& producer = *range->producer;
                if (producer.submission != read.submission || producer.recording != read.recording ||
                    (producer.queue != queue && !completed(producer.completion))) return false;
                offset = range->span.end;
            }
        }
        return true;
    }

    void submit(List list, Queue queue, Completion completion, bool tracked, std::size_t part = 0)
    {
        std::lock_guard guard(mutex_);
        const auto it = recordings_.find(list);
        if (failed_ || it == recordings_.end() || part > it->second.earlier.size()) return;
        const auto& recording = it->second;
        const auto& writes = recording.earlier.empty() ? recording.writes :
            (part == recording.earlier.size() ? recording.active.writes : recording.earlier[part].writes);
        if (writes.empty()) return;
        try {
            const auto producer = tracked ?
                std::make_shared<const Source>(Source{++last_submission_, list, queue, std::move(completion)}) : nullptr;
            for (const auto& [resource, ranges] : writes) {
                auto& known = committed_[resource];
                for (const auto& range : ranges) {
                    const auto source = range.copied ? producer : nullptr;
                    replace(known, {range.span, source != nullptr, source});
                }
                known.erase(std::remove_if(known.begin(), known.end(), [](const auto& range) {
                    return !range.copied;
                }), known.end());
                if (known.empty()) committed_.erase(resource);
            }
        } catch (const std::bad_alloc&) {
            failed_ = true;
        }
    }

    void reset(List list)
    {
        std::lock_guard guard(mutex_);
        recordings_.erase(list);
    }

    void forget_resource(Resource resource)
    {
        std::lock_guard guard(mutex_);
        committed_.erase(resource);
        for (auto& [list, recording] : recordings_) {
            recording.writes.erase(resource);
            recording.active.writes.erase(resource);
            for (auto& part : recording.earlier) part.writes.erase(resource);
        }
    }

    // A write outside a guest recording, such as the internal CPU upload
    // queue, replaces exactly the destination bytes without granting proof.
    void invalidate(Resource resource, std::uint64_t offset, std::uint64_t bytes)
    {
        if (!valid(offset, bytes)) return;
        std::lock_guard guard(mutex_);
        if (failed_) return;
        const auto known = committed_.find(resource);
        if (known == committed_.end()) return;
        try {
            auto& ranges = known->second;
            replace(ranges, {{offset, offset + bytes}, false, {}});
            ranges.erase(std::remove_if(ranges.begin(), ranges.end(), [](const auto& range) {
                return !range.copied;
            }), ranges.end());
            if (ranges.empty()) committed_.erase(known);
        } catch (const std::bad_alloc&) {
            failed_ = true;
        }
    }

private:
    static bool valid(std::uint64_t offset, std::uint64_t bytes) { return bytes && bytes <= UINT64_MAX - offset; }

    static const Ranges* ranges_of(const Resources& resources, Resource resource)
    {
        const auto found = resources.find(resource);
        return found == resources.end() ? nullptr : &found->second;
    }

    static const Range* first_after(const Ranges* ranges, std::uint64_t offset)
    {
        if (!ranges) return nullptr;
        const auto found = std::upper_bound(ranges->begin(), ranges->end(), offset, [](auto at, const auto& range) {
            return at < range.span.end;
        });
        return found == ranges->end() ? nullptr : &*found;
    }

    static void replace(Ranges& ranges, Range replacement)
    {
        auto first = std::lower_bound(ranges.begin(), ranges.end(), replacement.span.begin,
            [](const auto& range, auto at) { return range.span.end < at; });
        auto last = first;
        std::optional<Range> before, after;
        while (last != ranges.end() && last->span.begin <= replacement.span.end) {
            if (last->copied == replacement.copied && last->producer == replacement.producer) {
                replacement.span.begin = (std::min)(replacement.span.begin, last->span.begin);
                replacement.span.end = (std::max)(replacement.span.end, last->span.end);
            } else {
                if (last->span.end <= replacement.span.begin) {
                    first = ++last;
                    continue;
                }
                if (last->span.begin >= replacement.span.end) break;
                if (last->span.begin < replacement.span.begin)
                    before = Range{{last->span.begin, replacement.span.begin}, last->copied, last->producer};
                if (last->span.end > replacement.span.end)
                    after = Range{{replacement.span.end, last->span.end}, last->copied, last->producer};
            }
            ++last;
        }
        auto at = ranges.erase(first, last);
        if (before) at = ranges.insert(at, std::move(*before)) + 1;
        at = ranges.insert(at, std::move(replacement)) + 1;
        if (after) ranges.insert(at, std::move(*after));
    }

    std::mutex mutex_;
    std::unordered_map<List, Recording> recordings_;
    Resources committed_;
    std::uint64_t last_submission_ = 0;
    bool failed_ = false;
};

} // namespace x2w_startup
