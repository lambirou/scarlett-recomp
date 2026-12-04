#include "startup_stubs/upload_reservation.h"
#include "startup_stubs/texture_slot_map.h"
#include "startup_stubs/compute_input_snapshots.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

namespace {

void check(bool ok, const char* what)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::exit(1);
    }
}

constexpr std::uint64_t kAlign = 512;

struct TestFence {
    std::uint64_t value = 0;
    std::uint64_t GetCompletedValue() const { return value; }
};

void check_ring_reuse()
{
    // Four 64 MiB reservations fill the 256 MiB budget. The queues run independently.
    constexpr auto bytes = max_upload_ring_bytes / 4;
    std::unique_ptr<unsigned char[]> storage(new unsigned char[max_upload_ring_bytes]);
    std::array<UploadRingChunk, 4> chunks{};
    UploadChunkMask recording = 0;
    for (unsigned i = 0; i < chunks.size(); ++i) {
        chunks[i] = {nullptr, storage.get() + i * bytes, bytes};
        const auto slice = reserve_upload_chunk(chunks[i], bytes);
        check(slice.mapped != nullptr, "fill ring");
        chunks[i].hold(recording, i);
        chunks[i].hold(recording, i);
        check(chunks[i].recordings == 1, "one hold per recording and chunk");
    }

    TestFence a, b;
    std::map<unsigned, UploadQueue<TestFence>> queues{{0, {&a, 1}}, {1, {&b, 1}}};
    for (auto& queue : queues) queue.second.submitted(recording, true);
    a.value = b.value = 1;
    auto& chunk = chunks[0];
    check(!reuse_upload_chunk(chunk, 0, bytes, queues).mapped, "closed list can be resubmitted");

    ++queues[1].value;
    queues[1].submitted(recording, true);
    const auto submitted = recording;
    discard_upload_chunks(recording, chunks.data());  // reset after the second submit on queue b
    check(!reuse_upload_chunk(chunk, 0, bytes, queues).mapped, "latest submit on every queue must complete");
    b.value = UINT64_MAX;
    check(!reuse_upload_chunk(chunk, 0, bytes, queues).mapped, "device removal is not completion");
    b.value = 2;
    const auto next = reuse_upload_chunk(chunk, 0, bytes, queues);
    check(next.mapped == storage.get() && next.offset == 0 && next.generation == 1,
          "320 MiB cumulative reservations reuse completed storage");

    queues[0].submitted(submitted, false);
    queues[0].submitted(submitted, true);
    check(!reuse_upload_chunk(chunk, 0, bytes, queues).mapped, "untracked submit prevents reuse");
}

void check_existing_before_growth()
{
    unsigned char storage[2][kAlign];
    std::vector<UploadRingChunk> chunks{{nullptr, storage[0], kAlign, kAlign},
                                        {nullptr, storage[1], kAlign, kAlign}};
    TestFence fence;
    std::map<unsigned, UploadQueue<TestFence>> queues{{0, {&fence, 1}}};
    queues[0].submitted(UploadChunkMask{1}, true);
    chunks[1].recordings = 1;
    unsigned index = 0;
    check(!reserve_existing_upload_chunk(chunks, 0, kAlign, queues, index).mapped,
          "held and in-flight chunks cannot be reused");
    fence.value = 1;
    const auto recycled = reserve_existing_upload_chunk(chunks, 0, kAlign, queues, index);
    check(recycled.mapped == storage[0] && index == 0 && recycled.generation == 1,
          "retired chunk is selected before growth");
}

void check_pressure_trim()
{
    constexpr auto mib = std::uint64_t{1} << 20;
    constexpr auto gib = 1024 * mib;
    UploadRingPressure pressure;
    check(!pressure.sample(4 * gib, 5 * gib), "enter host pressure only at the lower thresholds");
    check(pressure.sample(3 * gib, 10 * gib), "physical pressure enters trim");
    check(pressure.sample(5 * gib, 5 * gib), "commit headroom must also recover");
    check(!pressure.sample(5 * gib, 6 * gib), "both high thresholds clear pressure");

    unsigned char mapped[kAlign]{};
    std::vector<UploadRingChunk> chunks{{nullptr, mapped, kAlign, 0, 11, 0, 1000}};
    auto& chunk = chunks.front();
    const auto old = reserve_upload_chunk(chunk, kAlign);
    TestFence a{1}, b{0};
    std::map<unsigned, UploadQueue<TestFence>> queues{{0, {&a, 1}}, {1, {&b, 1}}};
    for (auto& queue : queues) queue.second.submitted(1, true);
    check(!upload_chunk_can_retire(chunk, 0, 4000, 0, queues), "second queue still using the page");
    b.value = 1;
    check(!upload_chunk_can_retire(chunk, 0, 4000, 1, queues), "still replayable closed list keeps its contents");
    UploadChunkMask recording = 0;
    chunk.hold(recording, 0);
    check(!upload_chunk_can_retire(chunk, 0, 4000, 0, queues), "active recording keeps its mapped page");
    discard_upload_chunks(recording, chunks.data());
    check(!upload_chunk_can_retire(chunk, 0, 999, 0, queues), "sampling before a concurrent reservation is safe");
    check(!upload_chunk_can_retire(chunk, 0, 2999, 0, queues), "recent reservation stays warm");
    check(upload_chunk_can_retire(chunk, 0, 3000, 0, queues), "idle completed page is reclaimable");
    retire_upload_chunk(chunk);
    check(!chunk.mapped && chunk.capacity == 0 && chunk.used == 0 && chunk.generation == 12, "trim leaves a tombstone");
    check(!hold_upload_reservation(old, chunks, 0, recording), "trim invalidates old slice");
    chunk.mapped = mapped;
    chunk.capacity = kAlign;
    const auto fresh = reserve_upload_chunk(chunk, kAlign);
    check(fresh && hold_upload_reservation(fresh, chunks, 0, recording) &&
          !hold_upload_reservation(old, chunks, 0, recording), "reusing the same slot and address does not revive old data");
}

void check_cached_map_reservation()
{
    using Map = x2w_startup::TextureSlotMap<unsigned>;
    x2w_startup::TextureSlotMapCache<Map, UploadReservation> cache;
    alignas(unsigned) unsigned char storage[kAlign];
    std::array<UploadRingChunk, 1> chunks{{{nullptr, storage, sizeof(storage)}}};
    std::map<unsigned, UploadQueue<TestFence>> queues;
    UploadChunkMask first_list = 0, second_list = 0;
    const auto stage = [&](unsigned value, UploadChunkMask& recording, bool& reused) {
        Map map(0);
        map.append(1, value);
        return cache.get(&chunks, map, [&](const Map& content) {
            unsigned index = 0;
            const auto slice = reserve_existing_upload_chunk(chunks, 0, kAlign, queues, index);
            if (slice) {
                chunks[index].hold(recording, index);
                content.write(reinterpret_cast<unsigned*>(slice.mapped));
            }
            return slice;
        }, reused, [&](const UploadReservation& slice) {
            return hold_upload_reservation(slice, chunks, 0, recording);
        });
    };
    bool reused = false;
    const auto first = stage(7, first_list, reused);
    check(first && !reused, "first map writes the upload");
    const auto same = stage(7, second_list, reused);
    check(same.mapped == first.mapped && reused && chunks[0].recordings == 2,
          "the same bytes share a slice with independent recording holds");
    check(!stage(9, second_list, reused) && !reused && reinterpret_cast<const unsigned*>(first.mapped)[2] == 7,
          "changed bytes cannot overwrite a held map");
    discard_upload_chunks(first_list, chunks.data());
    discard_upload_chunks(second_list, chunks.data());
    const auto changed = stage(9, first_list, reused);
    check(changed && !reused && changed.generation != first.generation, "changed bytes recycle the retired chunk");
    check(!stage(7, second_list, reused) && !reused && second_list == 0,
          "the old cached map rejects the recycled generation");
    discard_upload_chunks(first_list, chunks.data());
    const auto refreshed = stage(7, second_list, reused);
    check(refreshed && !reused && reinterpret_cast<const unsigned*>(refreshed.mapped)[2] == 7,
          "retired storage is repopulated on the next cache miss");
    discard_upload_chunks(second_list, chunks.data());
}

void check_snapshot_pool()
{
    // The snapshot pool's chunks are numbered after the ring's in the same recording mask and the same per-queue table.
    check(snapshot_chunk_base == max_upload_chunks && max_snapshot_chunks == 8 && upload_chunk_bits == 40, "pool numbering");
    unsigned char storage[4 * kAlign];
    std::array<UploadRingChunk, 2> ring{};
    std::array<UploadRingChunk, 2> snap{};
    UploadRingChunk& chunk = snap[1];
    chunk = {nullptr, storage, sizeof(storage), sizeof(storage)};
    UploadChunkMask recording = 0;
    ring[1].hold(recording, 1);
    snap[0].hold(recording, snapshot_chunk_base + 0);
    snap[1].hold(recording, snapshot_chunk_base + 1);
    check(ring[1].recordings == 1 && snap[0].recordings == 1 && snap[1].recordings == 1 && ring[0].recordings == 0, "holds land in their pool");
    TestFence fence;
    std::map<unsigned, UploadQueue<TestFence>> queues{{0, {&fence, 1}}};
    queues[0].submitted(recording, true);
    check(!queues[0].completed(snapshot_chunk_base + 1), "a snapshot chunk in flight is not complete");
    fence.value = 1;
    check(queues[0].completed(snapshot_chunk_base + 1) && queues[0].completed(snapshot_chunk_base + 7), "completed, or never used");
    check(!reuse_upload_chunk(chunk, snapshot_chunk_base + 1, kAlign, queues).mapped, "a held chunk is not reused");
    discard_upload_chunks(recording, ring.data(), snap.data());
    check(recording == 0 && ring[1].recordings == 0 && snap[0].recordings == 0 && snap[1].recordings == 0, "discard releases both pools");
    const auto again = reuse_upload_chunk(chunk, snapshot_chunk_base + 1, kAlign, queues);
    check(again.mapped == storage && again.generation == 1, "a finished, unheld snapshot chunk is reused");
}

void check_snapshot_pool_totals()
{
    unsigned char storage[2][4 * kAlign];
    UploadRingChunk chunks[] = {{nullptr, storage[0], sizeof(storage[0])}, {nullptr, storage[1], sizeof(storage[1])}};
    SnapshotPoolTotals totals;
    check(reserve_upload_chunk(chunks[0], kAlign, &totals).mapped == storage[0], "first chunk");
    check(reserve_upload_chunk(chunks[0], 3 * kAlign, &totals).mapped == storage[0] + kAlign, "same chunk tail");
    check(reserve_upload_chunk(chunks[1], 2 * kAlign, &totals).mapped == storage[1], "second chunk");
    check(!reserve_upload_chunk(chunks[0], kAlign, &totals).mapped, "full chunk has no tail");
    TestFence fence;
    std::map<unsigned, UploadQueue<TestFence>> queues{{0, {&fence, 1}}};
    queues.at(0).submitted(UploadChunkMask{1} << snapshot_chunk_base, true);
    check(!reuse_upload_chunk(chunks[0], snapshot_chunk_base, kAlign, queues, &totals).mapped, "in-flight chunk");
    fence.value = 1;
    check(reuse_upload_chunk(chunks[0], snapshot_chunk_base, kAlign, queues, &totals).mapped == storage[0], "recycle first chunk");

    check(!totals.note_refusal(SnapshotRefusal::invalid_size), "invalid size stays silent");
    for (int i = 0; i < 10; ++i)
        check(totals.note_refusal(SnapshotRefusal::no_unused_capacity) == (i < 8), "first eight capacity details");
    check(!totals.note_refusal(SnapshotRefusal::no_device), "detail cap shared across causes");
    check(!totals.note_refusal(SnapshotRefusal::create_failed), "create failure after cap");
    check(!totals.note_refusal(SnapshotRefusal::map_failed), "map failure after cap");
    check(!totals.note_refusal(SnapshotRefusal::map_failed), "repeat map failure after cap");
    check(!totals.note_refusal(SnapshotRefusal::bookkeeping_failed), "bookkeeping failure after cap");

    char line[512];
    totals.report(line, sizeof(line), 2);
    check(!std::strcmp(line, "snapshot pool: used 1536 bytes, high-water 3072 bytes, chunks 2, reserved 3584 bytes in 4 reservations, "
                            "refusals (invalid_size 1, no_unused_capacity 10, no_device 1, create_failed 1, map_failed 2, bookkeeping_failed 1)"),
          "summary retains the peak and every refusal, and subtracts the recycled bytes");
}

// X2W_D3D12_RING_RELEASE_AT_SUBMIT=1 bookkeeping: a closed list stops holding its chunks once its submit is fenced,
// the fence alone then guards the chunks, and a later submit of the same list before its Reset fences the intact
// chunks again and reports the reused ones.
void check_release_at_submit()
{
    constexpr std::uint64_t bytes = 4 * kAlign;
    unsigned char storage[2][bytes];
    std::array<UploadRingChunk, 2> chunks{};
    UploadChunkMask recording = 0;
    for (unsigned i = 0; i < chunks.size(); ++i) {
        chunks[i] = {nullptr, storage[i], bytes};
        check(reserve_upload_chunk(chunks[i], bytes).mapped != nullptr, "release: fill chunk");
        chunks[i].hold(recording, i);
    }

    TestFence fence;
    std::map<unsigned, UploadQueue<TestFence>> queues{{0, {&fence, 1}}};
    queues[0].submitted(recording, true);
    check(!reuse_upload_chunk(chunks[0], 0, bytes, queues).mapped, "release: a closed list holds until released");

    ReleasedUploadChunks released;
    release_upload_chunks_at_submit(recording, chunks.data(), released);
    check(recording == 0 && chunks[0].recordings == 0 && chunks[1].recordings == 0, "release: holds dropped");
    check(released.chunks == 3 && released.generation[0] == 0 && released.generation[1] == 0,
          "release: chunks and generations recorded");
    check(!reuse_upload_chunk(chunks[0], 0, bytes, queues).mapped, "release: the fence still guards the chunk");

    fence.value = 1;
    const auto reused = reuse_upload_chunk(chunks[0], 0, bytes, queues);
    check(reused.mapped == storage[0] && reused.generation == 1, "release: chunk reused after the fence");

    UploadChunkMask recycled = UINT64_MAX;
    const auto intact = resubmitted_upload_chunks(released, chunks.data(), recycled);
    check(intact == 2 && recycled == 1, "release: a resubmit finds chunk 1 intact and chunk 0 reused");

    ++queues[0].value;
    queues[0].submitted(intact, true);
    check(!reuse_upload_chunk(chunks[1], 1, bytes, queues).mapped, "release: the resubmit fences the intact chunk");
    fence.value = 2;
    check(reuse_upload_chunk(chunks[1], 1, bytes, queues).mapped != nullptr,
          "release: the intact chunk is reused after the resubmit's fence");
    check(resubmitted_upload_chunks(released, chunks.data(), recycled) == 0 && recycled == 3,
          "release: both chunks reported once reused");
}

void check_snapshot_release_at_submit()
{
    constexpr unsigned ring_index = max_upload_chunks - 1;
    constexpr unsigned snapshot_index = upload_chunk_bits - 1;
    constexpr auto ring_bit = UploadChunkMask{1} << ring_index;
    constexpr auto snapshot_bit = UploadChunkMask{1} << snapshot_index;
    constexpr auto both = ring_bit | snapshot_bit;
    unsigned char storage[2][kAlign];
    std::array<UploadRingChunk, max_upload_chunks> ring{};
    std::array<UploadRingChunk, max_snapshot_chunks> snapshots{};
    auto& ring_chunk = ring.back();
    auto& snapshot = snapshots.back();
    ring_chunk = {nullptr, storage[0], kAlign, kAlign, 2};
    snapshot = {nullptr, storage[1], kAlign, kAlign, 3};
    UploadChunkMask recording = 0;
    ring_chunk.hold(recording, ring_index);
    snapshot.hold(recording, snapshot_index);
    check(recording == both, "snapshot release: both boundary bits are recorded");

    TestFence first, second;
    std::map<unsigned, UploadQueue<TestFence>> queues{{0, {&first, 1}}, {1, {&second, 1}}};
    queues[0].submitted(recording, true);
    ReleasedUploadChunks released;
    release_upload_chunks_at_submit(recording, ring.data(), released, snapshots.data());
    check(!recording && !ring_chunk.recordings && !snapshot.recordings, "snapshot release: both holds dropped");
    check(released.chunks == both && released.generation[ring_index] == 2 && released.generation[snapshot_index] == 3,
          "snapshot release: both generations saved");
    check(!reuse_upload_chunk(snapshot, snapshot_index, kAlign, queues).mapped,
          "snapshot release: first fence guards the snapshot after release");

    UploadChunkMask recycled = UINT64_MAX;
    const auto intact = resubmitted_upload_chunks(released, ring.data(), recycled, snapshots.data());
    check(intact == both && !recycled, "snapshot release: intact resubmit includes both pools");
    queues[1].submitted(intact, true);
    first.value = 1;
    check(!reuse_upload_chunk(snapshot, snapshot_index, kAlign, queues).mapped,
          "snapshot release: the other queue's resubmit fence still guards reuse");
    second.value = 1;
    const auto reused = reuse_upload_chunk(snapshot, snapshot_index, kAlign, queues);
    check(reused.mapped == storage[1] && reused.generation == 4, "snapshot release: reuse after both fences");
    check(resubmitted_upload_chunks(released, ring.data(), recycled, snapshots.data()) == ring_bit &&
          recycled == snapshot_bit, "snapshot release: a recycled snapshot alone invalidates the recording");
}

void check_fixed_compute_snapshot()
{
    using Cache = x2w_startup::ComputeInputSnapshots;
    constexpr std::uint64_t address = 0x80000000;
    std::array<unsigned char, 2048> cpu{};
    std::array<unsigned char, 16 * 1024> mapped{};
    auto* resource = reinterpret_cast<ID3D12Resource*>(mapped.data());
    std::array<UploadRingChunk, 1> chunks{{{resource, mapped.data(), mapped.size()}}};
    UploadChunkMask recording = 0;
    bool readable = true, room = true;
    unsigned reads = 0, holds = 0, reservations = 0;
    int owner = 0, replacement_owner = 0;
    Cache open;
    const auto stage = [&](Cache& cache, const void* key, std::size_t bytes = 2048) {
        return Cache::stage(&cache, key, address, bytes,
            [&](void* dest, std::uint64_t source, std::size_t size) {
                ++reads;
                check(source == address && size <= cpu.size(), "read exact fixed input range");
                if (!readable) return false;
                std::memcpy(dest, cpu.data(), size);
                return true;
            }, [&](std::size_t size) {
                ++reservations;
                if (!room) return UploadReservation{};
                const auto slice = reserve_upload_chunk(chunks[0], size);
                if (slice) chunks[0].hold(recording, 0);
                return slice;
            }, [&](const UploadReservation& slice) {
                ++holds;
                return hold_upload_reservation(slice, chunks, 0, recording);
            });
    };

    cpu[3] = 0x5a;
    const auto first = stage(open, &owner);
    auto same = stage(open, &owner);
    check(first.status == Cache::staged && same.status == Cache::reused && same.slice.offset == first.slice.offset &&
          first.slice.mapped[3] == 0x5a && reads == 2 && holds == 1 && reservations == 1,
          "unchanged fixed input still reads live bytes and holds the original generation");

    readable = false;
    const auto fault = stage(open, &owner);
    check(fault.status == Cache::unreadable && !fault.slice && reads == 3 && holds == 1 && reservations == 1,
          "an unreadable input neither borrows its old bytes nor reserves a slice");
    readable = true;
    cpu[3] = 0xa5;
    const auto edited = stage(open, &owner);
    check(edited.status == Cache::staged && edited.slice.offset != first.slice.offset &&
          edited.slice.mapped[3] == 0xa5 && first.slice.mapped[3] == 0x5a,
          "changing title bytes preserves the first recorded snapshot");

    Cache next;
    const auto new_recording = stage(next, &owner);
    const auto new_owner = stage(open, &replacement_owner);
    const auto new_size = stage(open, &owner, 1024);
    check(new_recording.status == Cache::staged && new_recording.slice.offset != edited.slice.offset &&
          new_owner.status == Cache::staged && new_owner.slice.offset != edited.slice.offset &&
          new_size.status == Cache::staged && new_size.slice.offset != edited.slice.offset,
          "the recording, owner and view size are all part of reuse identity");

    ++chunks[0].generation;
    const auto stale = stage(open, &owner);
    check(stale.status == Cache::staged && stale.slice.generation != edited.slice.generation &&
          stale.slice.offset != edited.slice.offset, "a generation mismatch forces a new reservation");

    room = false;
    cpu[3] ^= 1;
    const auto full = stage(open, &owner);
    check(full.status == Cache::unavailable && !full.slice && stale.slice.mapped[3] == 0xa5,
          "allocation failure reports capacity separately without publishing edited bytes");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "--snapshot-pool-totals")) {
        check_snapshot_pool_totals();
        return 0;
    }
    if (argc == 2 && !std::strcmp(argv[1], "--fixed-compute-snapshot")) {
        check_fixed_compute_snapshot();
        return 0;
    }
    unsigned char storage_a[4 * kAlign];
    unsigned char storage_b[8 * kAlign];
    std::vector<UploadRingChunk> chunks;
    chunks.push_back({nullptr, storage_a, sizeof(storage_a), 0});

    const auto first = reserve_upload_chunk(chunks[0], 2 * kAlign);
    check(first.mapped == storage_a && first.offset == 0, "initial reservation");
    check(chunks[0].used == 2 * kAlign, "initial cursor");
    first.mapped[0] = 0xa5;
    first.mapped[2 * kAlign - 1] = 0x5a;

    const auto refused = reserve_upload_chunk(chunks[0], 3 * kAlign);
    check(!refused.mapped && !refused.resource && refused.offset == 0,
          "insufficient tail refuses the reservation");
    check(chunks[0].used == 2 * kAlign, "refusal preserves cursor");

    chunks.push_back({nullptr, storage_b, sizeof(storage_b), 0});
    const auto second = reserve_upload_chunk(chunks[1], 3 * kAlign);
    check(second.mapped == storage_b && second.offset == 0, "new chunk reservation");
    second.mapped[0] = 0xc3;
    chunks.reserve(chunks.capacity() + 1);
    check(first.mapped[0] == 0xa5 && first.mapped[2 * kAlign - 1] == 0x5a,
          "first mapped reservation survives vector growth");
    check(second.mapped[0] == 0xc3, "new mapped reservation survives vector growth");

    const auto next = reserve_upload_chunk(chunks[1], 5 * kAlign);
    check(next.mapped == storage_b + 3 * kAlign && next.offset == 3 * kAlign,
          "exact remaining active tail");
    check(chunks[1].used == chunks[1].capacity, "active cursor reaches capacity");
    check(!reserve_upload_chunk(chunks[1], kAlign).mapped, "full active chunk refuses");
    check(chunks[1].used == chunks[1].capacity, "active refusal preserves cursor");

    const auto older = reserve_upload_chunk(chunks[0], 2 * kAlign);
    check(older.mapped == storage_a + 2 * kAlign && older.offset == 2 * kAlign,
          "older chunk reserves only previously unused bytes");
    older.mapped[0] = 0x7d;
    check(chunks[0].used == chunks[0].capacity, "older cursor reaches capacity");
    check(!reserve_upload_chunk(chunks[0], kAlign).mapped, "full older chunk refuses");
    check(chunks[0].used == chunks[0].capacity && storage_a[0] == 0xa5 &&
          storage_a[2 * kAlign - 1] == 0x5a && storage_a[2 * kAlign] == 0x7d,
          "existing reservations survive exhaustion");

    check_ring_reuse();
    check_existing_before_growth();
    check_pressure_trim();
    check_cached_map_reservation();
    check_snapshot_pool();
    check_release_at_submit();
    check_snapshot_release_at_submit();
    check_fixed_compute_snapshot();
    std::puts("upload_reservation_check: all checks passed");
    return 0;
}
