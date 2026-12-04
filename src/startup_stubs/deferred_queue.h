#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace x2w_startup {

enum class DeferredQueueAttempt { complete, retry, failed };
enum class DeferredQueueAdmission { accepted, full, failed, stopped, invalid, out_of_memory };
enum class DeferredQueueState { idle, pending, failed };

// The native queue identity must remain stable while jobs hold it. A payload
// owns the frozen recording or queue arguments for as long as the job is live.
template<class Payload>
class DeferredQueue {
public:
    using QueueId = const void*;
    using Attempt = std::function<DeferredQueueAttempt(QueueId, const Payload&)>;

    // The callback runs on the worker and may call try_enqueue, state or wake.
    // It must return promptly. Return retry for an unmet dependency, without
    // repeating work already issued by an earlier attempt. Failed heads and
    // their successors remain parked until teardown. An exception fails the head.
    DeferredQueue(std::size_t limit, Attempt attempt) : limit_(limit), attempt_(std::move(attempt))
    {
        if (!limit_ || !attempt_) throw std::invalid_argument("deferred queue needs capacity and an attempt callback");
        heads_.reserve(limit_);
        worker_ = std::thread([this] { serve(); });
    }

    DeferredQueue(const DeferredQueue&) = delete;
    DeferredQueue& operator=(const DeferredQueue&) = delete;

    ~DeferredQueue()
    {
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        worker_.join();
    }

    // Capacity includes running and parked jobs. Failed or full admission
    // leaves the caller responsible for the operation and its ordering.
    [[nodiscard]] DeferredQueueAdmission try_enqueue(QueueId queue, std::shared_ptr<const Payload> payload)
    {
        if (!queue || !payload) return DeferredQueueAdmission::invalid;
        {
            const std::lock_guard lock(mutex_);
            if (stopping_) return DeferredQueueAdmission::stopped;
            const auto head = first(queue);
            if (head != jobs_.end() && head->failed) return DeferredQueueAdmission::failed;
            if (jobs_.size() == limit_) return DeferredQueueAdmission::full;
            try {
                jobs_.push_back({queue, payload});
            } catch (const std::bad_alloc&) {
                return DeferredQueueAdmission::out_of_memory;
            }
            ++revision_;
        }
        changed_.notify_one();
        return DeferredQueueAdmission::accepted;
    }

    void wake()
    {
        {
            const std::lock_guard lock(mutex_);
            ++revision_;
        }
        changed_.notify_one();
    }

    [[nodiscard]] DeferredQueueState state(QueueId queue) const
    {
        const std::lock_guard lock(mutex_);
        const auto head = first(queue);
        if (head == jobs_.end()) return DeferredQueueState::idle;
        return head->failed ? DeferredQueueState::failed : DeferredQueueState::pending;
    }

    [[nodiscard]] std::size_t pending() const
    {
        const std::lock_guard lock(mutex_);
        return jobs_.size();
    }

private:
    struct Job {
        QueueId queue;
        std::shared_ptr<const Payload> payload;
        bool failed = false;
    };
    using Jobs = std::list<Job>;

    [[nodiscard]] typename Jobs::const_iterator first(QueueId queue) const
    {
        return std::find_if(jobs_.begin(), jobs_.end(), [queue](const Job& job) { return job.queue == queue; });
    }

    void serve()
    {
        Jobs finished;
        std::unique_lock lock(mutex_);
        while (!stopping_) {
            const auto observed = revision_;
            heads_.clear();
            for (auto job = jobs_.begin(); job != jobs_.end(); ++job) {
                if (std::none_of(heads_.begin(), heads_.end(), [&](auto head) { return head->queue == job->queue; }))
                    heads_.push_back(job);
            }

            bool progress = false;
            bool waiting = false;
            for (auto head : heads_) {
                if (stopping_) break;
                if (head->failed) continue;
                lock.unlock();
                auto result = DeferredQueueAttempt::failed;
                try {
                    result = attempt_(head->queue, *head->payload);
                } catch (...) {
                    // Retain the head and preserve the queue's order.
                }
                lock.lock();
                if (result == DeferredQueueAttempt::complete) {
                    finished.splice(finished.end(), jobs_, head);
                    progress = true;
                } else if (result == DeferredQueueAttempt::retry) {
                    waiting = true;
                } else {
                    head->failed = true;
                }
            }
            // Releasing recording resources can call outside the scheduler.
            lock.unlock();
            finished.clear();
            lock.lock();

            if (progress) continue;
            const auto changed = [&] { return stopping_ || revision_ != observed; };
            if (waiting) changed_.wait_for(lock, std::chrono::milliseconds(1), changed);
            else changed_.wait(lock, changed);
        }
    }

    const std::size_t limit_;
    const Attempt attempt_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    Jobs jobs_;
    std::vector<typename Jobs::iterator> heads_;
    std::size_t revision_ = 0;
    bool stopping_ = false;
    std::thread worker_;
};

}  // namespace x2w_startup
