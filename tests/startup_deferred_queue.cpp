#include "startup_stubs/deferred_queue.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using x2w_startup::DeferredQueue;
using x2w_startup::DeferredQueueAdmission;
using x2w_startup::DeferredQueueAttempt;
using x2w_startup::DeferredQueueState;

enum class Operation { prefix, copy, signal, wait, present, producer, invalid };

struct Packet {
    Operation operation;
    int destination = 0;
};

template<class Condition>
bool eventually(Condition condition)
{
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
        if (condition()) return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return condition();
}

bool cross_queue_progress()
{
    int render_queue, producer_queue, other_queue;
    std::atomic<bool> allow_producer{false};
    std::atomic<bool> waiting_for_producer{false};
    std::mutex log_mutex;
    std::vector<std::pair<Operation, int>> events;
    bool position_reached = false;
    int source = 4;
    int fence = 0;
    DeferredQueue<Packet>* scheduler = nullptr;
    DeferredQueue<Packet> deferred(5, [&](const void* native, const Packet& packet) {
        // The worker must leave its queue mutex unlocked during callbacks.
        if (scheduler->state(native) != DeferredQueueState::pending) return DeferredQueueAttempt::failed;
        int observed = 0;
        switch (packet.operation) {
        case Operation::prefix:
            position_reached = true;
            break;
        case Operation::copy:
            if (!position_reached) return DeferredQueueAttempt::failed;
            if (source != 5) {
                waiting_for_producer = true;
                return DeferredQueueAttempt::retry;
            }
            observed = 100 * packet.destination + source;
            break;
        case Operation::signal:
            fence = 1;
            break;
        case Operation::wait:
            if (!fence) return DeferredQueueAttempt::retry;
            break;
        case Operation::present:
            break;
        case Operation::producer:
            if (!allow_producer) return DeferredQueueAttempt::retry;
            source = 5;
            break;
        case Operation::invalid:
            return DeferredQueueAttempt::failed;
        }
        const std::lock_guard lock(log_mutex);
        events.emplace_back(packet.operation, observed);
        return DeferredQueueAttempt::complete;
    });
    scheduler = &deferred;

    const auto enqueue = [&](const void* queue, Operation operation) {
        return deferred.try_enqueue(queue, std::make_shared<const Packet>(Packet{operation}));
    };
    Packet recording{Operation::copy, 7};
    auto closed = std::make_shared<const Packet>(recording);
    const std::weak_ptr<const Packet> kept = closed;
    if (enqueue(&render_queue, Operation::prefix) != DeferredQueueAdmission::accepted ||
        deferred.try_enqueue(&render_queue, closed) != DeferredQueueAdmission::accepted) return false;
    recording = {Operation::copy, 9};  // Reset the caller's recording while the original submit is pending.
    closed.reset();
    if (!eventually([&] { return waiting_for_producer.load(); }) || kept.expired()) return false;
    if (enqueue(&render_queue, Operation::signal) != DeferredQueueAdmission::accepted ||
        enqueue(&render_queue, Operation::wait) != DeferredQueueAdmission::accepted ||
        enqueue(&render_queue, Operation::present) != DeferredQueueAdmission::accepted ||
        enqueue(&producer_queue, Operation::producer) != DeferredQueueAdmission::accepted ||
        enqueue(&other_queue, Operation::present) != DeferredQueueAdmission::full || deferred.pending() != 5)
        return false;
    {
        const std::lock_guard lock(log_mutex);
        if (events != std::vector<std::pair<Operation, int>>{{Operation::prefix, 0}}) return false;
    }
    allow_producer = true;
    deferred.wake();
    if (!eventually([&] { return deferred.pending() == 0 && kept.expired(); })) return false;
    const std::vector<std::pair<Operation, int>> expected{
        {Operation::prefix, 0}, {Operation::producer, 0}, {Operation::copy, 705},
        {Operation::signal, 0}, {Operation::wait, 0}, {Operation::present, 0},
    };
    const std::lock_guard lock(log_mutex);
    return events == expected;
}

bool failed_queue_stays_in_order()
{
    int failed_queue, other_queue;
    std::atomic<bool> context_invalid{false};
    std::atomic<bool> waiting{false};
    std::atomic<unsigned> other_runs{0};
    std::atomic<unsigned> successors{0};
    const auto head = std::make_shared<const Packet>(Packet{Operation::invalid});
    const auto successor = std::make_shared<const Packet>(Packet{Operation::signal});
    DeferredQueue<Packet> deferred(3, [&](const void* queue, const Packet& packet) {
        if (packet.operation == Operation::invalid) {
            if (context_invalid) return DeferredQueueAttempt::failed;
            waiting = true;
            return DeferredQueueAttempt::retry;
        }
        if (queue == &failed_queue) ++successors;
        else ++other_runs;
        return DeferredQueueAttempt::complete;
    });

    if (deferred.try_enqueue(&failed_queue, head) != DeferredQueueAdmission::accepted ||
        deferred.try_enqueue(&failed_queue, successor) != DeferredQueueAdmission::accepted ||
        !eventually([&] { return waiting.load(); })) return false;
    context_invalid = true;  // External publication is discovered by the worker's poll.
    if (!eventually([&] { return deferred.state(&failed_queue) == DeferredQueueState::failed; }) ||
        deferred.try_enqueue(&failed_queue, successor) != DeferredQueueAdmission::failed ||
        deferred.try_enqueue(&other_queue, successor) != DeferredQueueAdmission::accepted ||
        !eventually([&] { return deferred.state(&other_queue) == DeferredQueueState::idle; })) return false;
    return successors == 0 && other_runs == 1 && deferred.pending() == 2;
}
}  // namespace

int main()
{
    if (!cross_queue_progress()) {
        std::fputs("deferred submit did not preserve recording, capacity or cross-queue progress\n", stderr);
        return 1;
    }
    if (!failed_queue_stays_in_order()) {
        std::fputs("failed head did not isolate its own queue\n", stderr);
        return 2;
    }
    std::puts("deferred queue preserves recording ownership and per-queue order across retry and failure");
    return 0;
}
