#include "startup_stubs/resource_budget.h"
#include "startup_stubs/sampled_texture_policy.h"
#include "startup_stubs/texture_staging_budget.h"
#include "startup_stubs/texture_slot_map.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>

using x2w_startup::TextureStagingBudget;

template <std::size_t Words>
std::array<unsigned, Words> sparse_lookup(const std::vector<unsigned>& data, unsigned slot)
{
    auto word = x2w::mesh_heap_null_record;
    if (slot < x2w::raw_heap_slot_count) {
        const auto page = data.at(slot >> x2w::raw_heap_page_shift);
        const auto block = (slot >> x2w::mesh_heap_block_shift) & (x2w::mesh_heap_blocks_per_page - 1);
        const auto header = page + block * x2w::mesh_heap_block_words;
        const auto mask = data.at(header);
        const auto bit = 1u << (slot & 31);
        if (mask & bit) {
            unsigned rank = 0;
            for (auto earlier = mask & (bit - 1); earlier; earlier &= earlier - 1) ++rank;
            word = data.at(header + 1) + rank * Words;
        }
    }
    std::array<unsigned, Words> result;
    for (std::size_t i = 0; i < Words; ++i) result[i] = data.at(word + i);
    return result;
}

bool verify_upload_origins()
{
    using namespace x2w_budget;
    const auto map = static_cast<unsigned>(UploadOrigin::mesh86_map);
    const auto title = static_cast<unsigned>(UploadOrigin::title_slot148);
    auto* map_ticket = new Ticket(upload, 64 << 10, 1, UploadOrigin::mesh86_map);
    auto* title_ticket = new Ticket(upload, 128 << 10, 1, UploadOrigin::title_slot148);
    UploadCounts live_counts{}, retained_counts{}, released_counts{};
    snapshot(&live_counts);
    map_ticket->end_use();
    const auto retained = snapshot(&retained_counts);
    map_ticket->Release();
    title_ticket->Release();
    snapshot(&released_counts);
    return live_counts[map].bytes == (64 << 10) && live_counts[map].objects == 1 &&
        live_counts[title].bytes == (128 << 10) && live_counts[title].objects == 1 &&
        retained.retained[upload].bytes == retained_counts[map].bytes &&
        retained.live[upload].bytes == retained_counts[title].bytes &&
        released_counts[map].objects == 0 && released_counts[title].objects == 0;
}

int main()
{
    if (!verify_upload_origins()) {
        std::fprintf(stderr, "upload-origin counts disagreed with the allocation lifetime\n");
        return 1;
    }
    constexpr auto mib = TextureStagingBudget::mib;
    constexpr auto gib = 1024 * mib;
    TextureStagingBudget budget;
    const auto expect = [](const char* reason, const char* text) {
        if ((!reason && !text) || (reason && text && std::strstr(reason, text))) return true;
        std::fprintf(stderr, "expected %s, got %s\n", text ? text : "admission", reason ? reason : "admission");
        return false;
    };

    budget.begin_frame({8 * gib, 8 * gib}, {}, std::nullopt, 0);
    if (!expect(budget.admit(mib, mib), "local GPU") ||
        !expect(budget.admit(mib, 0), nullptr)) return 1;
    if (!expect(budget.admit(mib, 17 * mib, 16 * mib), "local GPU") ||
        !expect(budget.admit(mib, 16 * mib, 16 * mib), nullptr) ||
        !expect(budget.admit(32 * mib, mib, 16 * mib), "frame staging") ||
        !expect(budget.admit(mib, 1), "local GPU")) return 1;
    budget.begin_frame({8 * gib, 8 * gib}, {16 * gib, 16 * gib}, 8 * gib, 48 * gib);
    if (!expect(budget.admit(mib, 0), "shared GPU") ||
        !expect(budget.admit(mib, mib, 16 * mib), "shared GPU")) return 1;
    budget.begin_frame({5 * gib, 8 * gib}, {16 * gib, 16 * gib}, 8 * gib, 48 * gib);
    if (!expect(budget.admit(mib, 0), "shared GPU")) return 1;

    // Only 10 MiB can be committed above the reserve. Backing and upload
    // consume that allowance together. A refused request consumes nothing.
    budget.begin_frame({}, {}, 2 * gib + 10 * mib, 48 * gib);
    if (!expect(budget.admit(6 * mib, 5 * mib), "host commit") ||
        !expect(budget.admit(5 * mib, 5 * mib), nullptr) ||
        !expect(budget.admit(1, 0), "host commit")) return 1;

    // A failed query is transparent, but a measured zero is real pressure.
    budget.begin_frame({}, {}, 0, 48 * gib);
    if (!expect(budget.admit(1, 0), "host commit")) return 1;
    budget.begin_frame({8 * gib, 8 * gib}, {}, 2 * gib + 2 * mib, 48 * gib);
    if (!expect(budget.admit(mib, 2 * mib, 16 * mib), "host commit")) return 1;
    budget.begin_frame({}, {}, std::nullopt, 0);
    if (!expect(budget.admit(20 * mib, 0), nullptr) ||
        !expect(budget.admit(13 * mib, 0), "frame staging") ||
        !expect(budget.admit(12 * mib, 0), nullptr)) return 1;

    // Speculative uploads leave space for material feedback inside the same 32 MiB total.
    budget.begin_frame({}, {}, std::nullopt, 0, 0, 4);
    if (!expect(budget.admit(28 * mib, 0), nullptr) ||
        !expect(budget.wait_reason(1, 0), "reserved for material feedback") ||
        !expect(budget.wait_reason(1, 0, 0, true), nullptr) ||
        !expect(budget.admit(5 * mib, 0, 0, true), "frame staging") ||
        !expect(budget.admit(2 * mib, 0, 0, true), nullptr) ||
        !expect(budget.admit(1, 0), "reserved for material feedback") ||
        !expect(budget.admit(2 * mib, 0, 0, true), nullptr) ||
        !expect(budget.admit(1, 0, 0, true), "frame staging")) return 1;

    // Small speculative uploads must also leave candidate slots. Priority uses the same count.
    budget.begin_frame({}, {}, std::nullopt, 0, 0, 4);
    for (unsigned i = 0; i < 60; ++i)
        if (!expect(budget.admit(512, 0), nullptr)) return 1;
    if (!expect(budget.admit(512, 0), "reserved for material feedback")) return 1;
    for (unsigned i = 0; i < 4; ++i)
        if (!expect(budget.admit(512, 0, 0, true), nullptr)) return 1;
    if (!expect(budget.admit(512, 0, 0, true), "frame staging")) return 1;

    // Release unused reserved bytes after satisfying the demand, and reset the reserve with the frame.
    budget.begin_frame({}, {}, std::nullopt, 0, 0, 2);
    if (!expect(budget.admit(31 * mib, 0), "reserved for material feedback") ||
        !expect(budget.admit(mib / 4, 0, 0, true), nullptr) ||
        !expect(budget.admit(mib / 4, 0, 0, true), nullptr) ||
        !expect(budget.admit(31 * mib + mib / 2, 0), nullptr)) return 1;
    budget.begin_frame({}, {}, std::nullopt, 0);
    if (!expect(budget.admit(32 * mib, 0), nullptr)) return 1;

    budget.begin_frame({8 * gib, 8 * gib}, {16 * gib, 16 * gib}, std::nullopt, 0, 0, 4);
    if (!expect(budget.admit(mib, mib, 0, true), "local GPU") ||
        !expect(budget.admit(mib, mib, mib, true), "shared GPU")) return 1;
    budget.begin_frame({}, {}, 2 * gib + 2 * mib, 48 * gib, 0, 4);
    if (!expect(budget.admit(mib, 2 * mib, 0, true), "host commit") ||
        !expect(budget.admit(mib, mib, 0, true), nullptr)) return 1;

    // The following frame sees released space and grants new work. Bound
    // the work count even if many descriptors are for tiny subresources.
    budget.begin_frame({5 * gib, 8 * gib}, {}, 6 * gib, 48 * gib);
    for (unsigned i = 0; i < 64; ++i)
        if (!expect(budget.admit(512, 64 << 10), nullptr)) return 1;
    if (!expect(budget.admit(512, 0), "frame staging")) return 1;

    x2w_startup::SampledTextureRoom room;
    if (room.reserve(8 * gib, 0, 0, 500) != 4 * gib ||
        room.reserve(8 * gib, 2 * gib, 512 * mib, 1000) != 1536 * mib ||
        room.reserve(8 * gib, 2 * gib, 512 * mib, 21000) != 512 * mib ||
        room.reserve(8 * gib, 2112 * mib, 512 * mib, 21500) != 1472 * mib)
        return 1;
    budget.begin_frame({6 * gib, 8 * gib}, {}, 6 * gib, 48 * gib, 2 * gib);
    if (!expect(budget.admit(mib, 64 * mib), "local GPU") ||
        !expect(budget.admit(mib, 0), nullptr)) return 1;
    budget.begin_frame({6 * gib, 8 * gib}, {}, 6 * gib, 48 * gib, 512 * mib);
    if (!expect(budget.admit(mib, 64 * mib), nullptr)) return 1;

    using Block = x2w_startup::SampledTextureBlockSpace;
    Block block;
    if (block.next(1, 65536) != 0 || block.next(1, 3) != Block::unavailable ||
        block.next(Block::capacity + 1, 65536) != Block::unavailable)
        return 1;
    block.placed(0, 1);
    const auto offset = block.next(2 * mib, 65536);
    if (offset != 65536 || block.next(2 * mib, 65536) != offset) return 1;
    block.placed(offset, 2 * mib);
    if (block.next(1, 65536) != offset + 2 * mib || block.next(Block::capacity, 65536) != Block::unavailable) return 1;

    using MeshRecord = std::array<unsigned, 4>;
    const MeshRecord null_mesh{7, 0, 0, 0}, material{19, 31, 255, 3};
    x2w_startup::TextureSlotMap<MeshRecord> mesh(null_mesh);
    std::array<MeshRecord, 7> mesh_words{};
    if (mesh.bytes() != sizeof(null_mesh)) return 1;
    mesh.append(4, material);
    if (mesh.bytes() != 6 * sizeof(null_mesh)) return 1;
    mesh.write(mesh_words.data());
    for (unsigned i = 0; i < 5; ++i) if (mesh_words[i] != null_mesh) return 1;
    if (mesh_words[5] != material || mesh_words[6] != MeshRecord{}) return 1;

    const auto last_mesh_slot = x2w::raw_heap_slot_count - 1;
    const std::pair<unsigned, MeshRecord> occupied[]{
        {0, material}, {3, {49, 5, 9, 1}}, {31, {68, 8, 14, 2}}, {32, material},
        {255, material}, {256, {31, 10, 17, 3}}, {last_mesh_slot, material},
    };
    x2w_startup::SparseMeshTextureSlotMap sparse(null_mesh);
    for (const auto& [slot, record] : occupied) sparse.append(slot, record);
    const std::vector<unsigned> sparse_words(sparse.data(), sparse.data() + sparse.bytes() / sizeof(unsigned));
    for (const auto& [slot, record] : occupied) if (sparse_lookup<4>(sparse_words, slot) != record) return 1;
    for (const unsigned slot : {1u, 30u, 33u, 254u, 257u, 100000u, last_mesh_slot - 1, last_mesh_slot + 1, ~0u})
        if (sparse_lookup<4>(sparse_words, slot) != null_mesh) return 1;
    const auto full_mesh_bytes = (std::size_t{last_mesh_slot} + 2) * sizeof(MeshRecord);
    if (sparse.bytes() >= full_mesh_bytes / 128) return 1;
    std::printf("Sparse mesh map across %u slots: %zu -> %zu bytes\n", last_mesh_slot + 1, full_mesh_bytes, sparse.bytes());

    using PixelRecord = std::array<unsigned, 2>;
    const PixelRecord null_pixel{3, 4}, pixel2d{15, 4}, array{3, 27};
    x2w_startup::TextureSlotMap<PixelRecord> pixel(null_pixel);
    pixel.append(0, pixel2d);
    pixel.append(3, array);
    std::array<PixelRecord, 6> pixel_words{};
    if (pixel.bytes() != 5 * sizeof(null_pixel)) return 1;
    pixel.write(pixel_words.data());
    if (pixel_words != std::array<PixelRecord, 6>{null_pixel, pixel2d, null_pixel, null_pixel, array, PixelRecord{}})
        return 1;

    x2w_startup::PagedPixelTextureSlotMap paged_key(null_pixel), paged_changed(null_pixel);
    paged_key.append(256, pixel2d);
    paged_changed.append(256, array);
    if (paged_key.bytes() != paged_changed.bytes() || paged_key == paged_changed) return 1;

    constexpr unsigned logical_slots = 1u << 20;
    constexpr unsigned step = 4096;
    using Clock = std::chrono::steady_clock;
    std::array<double, 9> dense_ms{}, paged_ms{};
    std::size_t dense_bytes = 0, paged_bytes = 0;
    for (std::size_t sample = 0; sample < dense_ms.size(); ++sample) {
        auto start = Clock::now();
        x2w_startup::TextureSlotMap<PixelRecord> dense(null_pixel);
        dense.append(256, array);
        for (unsigned slot = step - 1; slot < logical_slots; slot += step) dense.append(slot, pixel2d);
        dense_bytes = dense.bytes();
        std::vector<PixelRecord> dense_data(dense_bytes / sizeof(PixelRecord));
        dense.write(dense_data.data());
        dense_ms[sample] = std::chrono::duration<double, std::milli>(Clock::now() - start).count();

        start = Clock::now();
        x2w_startup::PagedPixelTextureSlotMap paged(null_pixel);
        paged.append(256, array);
        for (unsigned slot = step - 1; slot < logical_slots; slot += step) paged.append(slot, pixel2d);
        paged_bytes = paged.bytes();
        const std::vector<unsigned> gpu_words(paged.data(), paged.data() + paged_bytes / sizeof(unsigned));
        paged_ms[sample] = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (paged_bytes >= dense_bytes / 8) return 1;

        const auto read = [&](unsigned slot) -> PixelRecord {
            constexpr unsigned mask = (1u << x2w::raw_heap_page_shift) - 1;
            const auto at = slot < x2w::raw_heap_slot_count
                ? gpu_words.at(slot >> x2w::raw_heap_page_shift) + 2 * (slot & mask)
                : x2w::raw_heap_directory_words;
            return {gpu_words.at(at), gpu_words.at(at + 1)};
        };
        for (unsigned slot = 0; slot < logical_slots; ++slot)
            if (read(slot) != dense_data[slot + 1]) return 1;
        if (read(logical_slots) != null_pixel || read(x2w::raw_heap_slot_count) != null_pixel) return 1;
    }
    std::sort(dense_ms.begin(), dense_ms.end());
    std::sort(paged_ms.begin(), paged_ms.end());
    std::printf("Pixel map at %u slots: %zu -> %zu bytes, median CPU construction and copy %.3f -> %.3f ms\n",
                logical_slots, dense_bytes, paged_bytes, dense_ms[4], paged_ms[4]);

    // Match the number of active pages in the late scene sample, with a
    // synthetic 32 records per active page. Check the two dimensions and
    // type-correct holes within populated pages and between them.
    constexpr unsigned pages = 1554, page_slots = 1u << x2w::raw_heap_page_shift;
    std::array<double, 9> legacy_ms{}, sparse_ms{};
    std::size_t legacy_bytes = 0, sparse_bytes = 0;
    const auto fill = [&](auto& map) {
        for (unsigned page = 0; page < pages; ++page)
            for (unsigned offset = 7; offset < page_slots; offset += 8)
                map.append(page * 5 * page_slots + offset, offset & 8 ? array : pixel2d);
    };
    for (std::size_t sample = 0; sample < legacy_ms.size(); ++sample) {
        auto start = Clock::now();
        x2w_startup::PagedPixelTextureSlotMap legacy(null_pixel);
        fill(legacy);
        legacy_bytes = legacy.bytes();
        const std::vector<unsigned> legacy_data(legacy.data(), legacy.data() + legacy_bytes / sizeof(unsigned));
        legacy_ms[sample] = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        start = Clock::now();
        x2w_startup::SparsePixelTextureSlotMap compact(null_pixel);
        fill(compact);
        sparse_bytes = compact.bytes();
        const std::vector<unsigned> compact_data(compact.data(), compact.data() + sparse_bytes / sizeof(unsigned));
        sparse_ms[sample] = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (compact.populated_pages() != pages || sparse_bytes >= legacy_bytes / 5) return 1;
        for (unsigned page = 0; page < pages; ++page) {
            const unsigned begin = page * 5 * page_slots;
            for (unsigned offset = 0; offset < page_slots; ++offset) {
                const auto legacy_word = legacy_data.at(begin >> x2w::raw_heap_page_shift) + offset * 2;
                if (sparse_lookup<2>(compact_data, begin + offset) !=
                    PixelRecord{legacy_data.at(legacy_word), legacy_data.at(legacy_word + 1)}) return 1;
            }
            if (sparse_lookup<2>(compact_data, begin + 255) != array ||
                sparse_lookup<2>(compact_data, begin + 256) != null_pixel) return 1;
        }
        if (sparse_lookup<2>(compact_data, x2w::raw_heap_slot_count) != null_pixel ||
            sparse_lookup<2>(compact_data, ~0u) != null_pixel) return 1;
    }
    std::sort(legacy_ms.begin(), legacy_ms.end());
    std::sort(sparse_ms.begin(), sparse_ms.end());
    std::printf("Pixel map at %u populated pages: paged %zu -> sparse %zu bytes, median CPU build and copy %.3f -> %.3f ms\n",
        pages, legacy_bytes, sparse_bytes, legacy_ms[4], sparse_ms[4]);

    using Map = x2w_startup::TextureSlotMap<MeshRecord>;
    using Upload = std::shared_ptr<std::vector<MeshRecord>>;
    constexpr unsigned last_slot = 337538, repeats = 24;
    const auto construct = [&](unsigned index) {
        Map map(null_mesh);
        MeshRecord value = material;
        value[0] += index;
        map.append(last_slot, value);
        return map;
    };
    const auto upload = [](const Map& map) {
        auto data = std::make_shared<std::vector<MeshRecord>>(map.bytes() / sizeof(MeshRecord));
        map.write(data->data());
        return data;
    };
    {
        x2w_startup::TextureSlotMapCache<Map, Upload> cache;
        int first_device = 0, second_device = 0;
        bool reused = false;
        auto map = construct(0);
        const auto failed = cache.get(&first_device, map, [](const Map&) { return Upload{}; }, reused);
        if (failed || reused) return 1;
        const auto first = cache.get(&first_device, map, upload, reused);
        if (!first || reused) return 1;
        auto same_map = construct(0);
        const auto next = cache.get(&second_device, same_map, upload, reused);
        if (!next || reused || next == first || next->back() != first->back()) return 1;
    }
    // Alternate two scene maps and compare the same upload work, checking
    // the null record and selected slot on every cache hit.
    std::array<double, 7> uncached_ms{}, cached_ms{};
    std::size_t uncached_bytes = 0, cached_bytes = 0;
    for (std::size_t sample = 0; sample < uncached_ms.size(); ++sample) {
        uncached_bytes = cached_bytes = 0;
        const auto begin = Clock::now();
        for (unsigned i = 0; i < repeats; ++i) {
            const auto map = construct(i % 2);
            const auto data = upload(map);
            if (data->back()[0] != material[0] + i % 2) return 1;
            uncached_bytes += map.bytes();
        }
        uncached_ms[sample] = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        x2w_startup::TextureSlotMapCache<Map, Upload> cache;
        const auto start = Clock::now();
        for (unsigned i = 0; i < repeats; ++i) {
            auto map = construct(i % 2);
            bool reused = false;
            const auto data = cache.get(&cache, map, [&](const Map& content) {
                cached_bytes += content.bytes();
                return upload(content);
            }, reused);
            if (reused != (i >= 2) || data->back()[0] != material[0] + i % 2 ||
                data->front() != null_mesh) return 1;
        }
        cached_ms[sample] = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (cached_bytes * (repeats / 2) != uncached_bytes) return 1;

        // Replacing a slot with changed metadata invalidates the exact key,
        // and eviction preserves the version held by an older recording.
        bool reused = false;
        auto map = construct(0);
        const auto retained = cache.get(&cache, map, upload, reused);
        if (!reused) return 1;
        for (unsigned version = 2; version < 6; ++version) {
            auto changed = construct(version);
            const auto next = cache.get(&cache, changed, upload, reused);
            if (reused || next == retained || next->back()[0] != material[0] + version) return 1;
        }
        if (retained->back() != material) return 1;
    }
    std::sort(uncached_ms.begin(), uncached_ms.end());
    std::sort(cached_ms.begin(), cached_ms.end());
    std::printf("Mesh map at %u draws: %zu -> %zu upload bytes, median CPU map writes %.3f -> %.3f ms\n",
                repeats, uncached_bytes, cached_bytes, uncached_ms[3], cached_ms[3]);
    return 0;
}
