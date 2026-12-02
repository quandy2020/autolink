/**
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace autolink {
namespace action {
namespace internal {

/**
 * @brief Shared event-driven executor and timer scheduler for Action RPCs.
 *
 * Replaces per-goal / per-RPC detached std::thread creation with:
 *   1. An adaptive worker pool (lazy-started, 2 core workers, up to 16
 *      elastic workers that auto-retire after 5s idle) so user callbacks and
 *      handle_accepted never block transport receiver threads and blocking
 *      callbacks cannot starve the pool.
 *   2. A single min-heap timer thread for RPC timeouts and fallback retries,
 *      dispatching fired timers onto the worker pool.
 */
class ActionExecutor
{
public:
    using TimerToken = uint64_t;
    static constexpr TimerToken kInvalidTimerToken = 0;

    static ActionExecutor& Instance() {
        static ActionExecutor instance;
        return instance;
    }

    ActionExecutor(const ActionExecutor&) = delete;
    ActionExecutor& operator=(const ActionExecutor&) = delete;

    void Post(std::function<void()> task) {
        if (!task) {
            return;
        }
        std::unique_lock<std::mutex> lock(pool_mutex_);
        if (stopping_) {
            return;
        }
        tasks_.push_back(std::move(task));
        ReapFinishedWorkersLocked();
        const bool need_core = total_workers_ < kCoreWorkers;
        const bool need_elastic =
            idle_workers_ == 0 && total_workers_ < kMaxWorkers;
        if (need_core || need_elastic) {
            const bool is_core = total_workers_ < kCoreWorkers;
            SpawnWorkerLocked(is_core);
        }
        lock.unlock();
        pool_cv_.notify_one();
    }

    TimerToken ScheduleAfter(std::chrono::steady_clock::duration delay,
                             std::function<void()> cb) {
        if (!cb) {
            return kInvalidTimerToken;
        }
        const auto deadline =
            std::chrono::steady_clock::now() +
            (delay < std::chrono::steady_clock::duration::zero()
                 ? std::chrono::steady_clock::duration::zero()
                 : delay);
        std::unique_lock<std::mutex> lock(timer_mutex_);
        if (timer_stopping_) {
            return kInvalidTimerToken;
        }
        if (!timer_started_) {
            timer_started_ = true;
            timer_thread_ = std::thread([this]() { TimerLoop(); });
        }
        const TimerToken token = next_token_++;
        if (next_token_ == kInvalidTimerToken) {
            next_token_ = 1;
        }
        const bool wake =
            timers_.empty() || deadline < timers_.top().deadline;
        timers_.push(TimerEntry{deadline, token, std::move(cb)});
        lock.unlock();
        if (wake) {
            timer_cv_.notify_one();
        }
        return token;
    }

    void CancelTimer(TimerToken token) {
        if (token == kInvalidTimerToken) {
            return;
        }
        std::lock_guard<std::mutex> lock(timer_mutex_);
        if (timer_stopping_ || timers_.empty()) {
            return;
        }
        canceled_tokens_.insert(token);
        // Trim canceled entries from top eagerly.
        while (!timers_.empty() &&
               canceled_tokens_.erase(timers_.top().token) > 0) {
            timers_.pop();
        }
        if (timers_.empty()) {
            canceled_tokens_.clear();
        }
    }

private:
    static constexpr std::size_t kCoreWorkers = 2;
    static constexpr std::size_t kMaxWorkers = 16;
    static constexpr auto kElasticIdleTimeout = std::chrono::seconds(5);

    struct WorkerSlot {
        std::thread thread;
        bool finished{false};
    };

    struct TimerEntry {
        std::chrono::steady_clock::time_point deadline;
        TimerToken token{kInvalidTimerToken};
        std::function<void()> callback;

        bool operator>(const TimerEntry& other) const noexcept {
            return deadline > other.deadline;
        }
    };

    ActionExecutor() = default;

    ~ActionExecutor() {
        // 1. Stop timer thread first so it stops posting new work.
        {
            std::lock_guard<std::mutex> lock(timer_mutex_);
            timer_stopping_ = true;
            while (!timers_.empty()) {
                timers_.pop();
            }
            canceled_tokens_.clear();
        }
        timer_cv_.notify_all();
        if (timer_thread_.joinable()) {
            timer_thread_.join();
        }

        // 2. Stop worker pool and join all workers.
        std::list<WorkerSlot> workers_to_join;
        {
            std::lock_guard<std::mutex> lock(pool_mutex_);
            stopping_ = true;
            tasks_.clear();
            workers_to_join.swap(workers_);
        }
        pool_cv_.notify_all();
        for (auto& slot : workers_to_join) {
            if (slot.thread.joinable()) {
                slot.thread.join();
            }
        }
    }

    void SpawnWorkerLocked(bool is_core) {
        workers_.emplace_back();
        auto slot_it = std::prev(workers_.end());
        ++total_workers_;
        slot_it->thread = std::thread(
            [this, slot_it, is_core]() { WorkerLoop(slot_it, is_core); });
    }

    void ReapFinishedWorkersLocked() {
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (it->finished) {
                if (it->thread.joinable()) {
                    it->thread.join();
                }
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void WorkerLoop(std::list<WorkerSlot>::iterator slot_it, bool is_core) {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(pool_mutex_);
                ++idle_workers_;
                if (is_core) {
                    pool_cv_.wait(lock, [this]() {
                        return stopping_ || !tasks_.empty();
                    });
                } else {
                    pool_cv_.wait_for(lock, kElasticIdleTimeout, [this]() {
                        return stopping_ || !tasks_.empty();
                    });
                }
                --idle_workers_;

                if (stopping_) {
                    slot_it->finished = true;
                    --total_workers_;
                    return;
                }
                if (tasks_.empty()) {
                    if (!is_core) {
                        slot_it->finished = true;
                        --total_workers_;
                        return;
                    }
                    continue;
                }
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            if (task) {
                try {
                    task();
                } catch (...) {
                    // Never allow user callback exceptions to terminate worker.
                }
            }
        }
    }

    void TimerLoop() {
        while (true) {
            std::function<void()> fired;
            {
                std::unique_lock<std::mutex> lock(timer_mutex_);
                while (!timer_stopping_) {
                    while (!timers_.empty() &&
                           canceled_tokens_.erase(timers_.top().token) > 0) {
                        timers_.pop();
                    }
                    if (timers_.empty()) {
                        canceled_tokens_.clear();
                        timer_cv_.wait(lock, [this]() {
                            return timer_stopping_ || !timers_.empty();
                        });
                        continue;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (timers_.top().deadline <= now) {
                        fired = std::move(
                            const_cast<TimerEntry&>(timers_.top()).callback);
                        timers_.pop();
                        break;
                    }
                    const auto next_deadline = timers_.top().deadline;
                    timer_cv_.wait_until(lock, next_deadline);
                }
                if (timer_stopping_) {
                    return;
                }
            }
            if (fired) {
                Post(std::move(fired));
            }
        }
    }

    std::mutex pool_mutex_;
    std::condition_variable pool_cv_;
    std::deque<std::function<void()>> tasks_;
    std::list<WorkerSlot> workers_;
    std::size_t total_workers_{0};
    std::size_t idle_workers_{0};
    bool stopping_{false};

    std::mutex timer_mutex_;
    std::condition_variable timer_cv_;
    std::priority_queue<TimerEntry, std::vector<TimerEntry>,
                        std::greater<TimerEntry>>
        timers_;
    std::unordered_set<TimerToken> canceled_tokens_;
    TimerToken next_token_{1};
    bool timer_started_{false};
    bool timer_stopping_{false};
    std::thread timer_thread_;
};

}  // namespace internal
}  // namespace action
}  // namespace autolink
