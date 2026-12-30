/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *****************************************************************************/

#include "autolink/transport/shm/condition_notifier.hpp"

#include <signal.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <ctime>
#include <errno.h>
#include <thread>

#include "autolink/common/log.hpp"
#include "autolink/common/util.hpp"

namespace autolink {
namespace transport {

using common::Hash;

namespace {

inline void CpuRelax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
}

inline uint64_t ChannelBit(uint64_t channel_id) {
    // Mix high and low bits before taking mod 64 for uniform bloom coverage.
    uint64_t h = channel_id ^ (channel_id >> 33);
    h *= 0xff51afd7ed558ccdULL;
    return 1ULL << ((h >> 58) & 63u);
}

}  // namespace

ConditionNotifier::ConditionNotifier() {
#ifdef __linux__
    key_ = static_cast<key_t>(Hash("/autolink/transport/shm/notifier_v3"));
#else
    // Different segment: the portable condvar is not in the Linux v3 layout.
    key_ = static_cast<key_t>(
        Hash("/autolink/transport/shm/notifier_v4_portable"));
#endif
    ADEBUG << "condition notifier key: " << key_;
    shm_size_ = sizeof(Indicator);

    if (!Init()) {
        AERROR << "fail to init condition notifier.";
        is_shutdown_.store(true);
        return;
    }
    next_seq_ = indicator_->next_seq.load(std::memory_order_acquire);
    ClaimListenerSlot();
    ADEBUG << "next_seq: " << next_seq_ << ", slot: " << slot_index_;
}

ConditionNotifier::~ConditionNotifier() {
    Shutdown();
}

void ConditionNotifier::ClaimListenerSlot() {
    if (indicator_ == nullptr) {
        return;
    }
    const int32_t my_pid = static_cast<int32_t>(getpid());
    for (uint32_t i = 0; i < kMaxListeners; ++i) {
        auto& slot = indicator_->listeners[i];
        int32_t cur = slot.pid.load(std::memory_order_acquire);
        // Reclaim slots left behind by crashed processes.
        if (cur != 0 && cur != my_pid && kill(cur, 0) == -1 && errno == ESRCH) {
            if (slot.pid.compare_exchange_strong(cur, 0,
                                                 std::memory_order_acq_rel)) {
                slot.sleeping.store(0, std::memory_order_relaxed);
                slot.channel_mask.store(0, std::memory_order_relaxed);
                cur = 0;
            }
        }
        if (cur == 0) {
            if (slot.pid.compare_exchange_strong(cur, my_pid,
                                                 std::memory_order_acq_rel)) {
                slot.sleeping.store(0, std::memory_order_relaxed);
                slot.channel_mask.store(kWildcardMask,
                                        std::memory_order_release);
                slot_index_ = static_cast<int32_t>(i);
                uint32_t hi = indicator_->active_slot_hi.load(
                    std::memory_order_relaxed);
                while (hi <= i &&
                       !indicator_->active_slot_hi.compare_exchange_weak(
                           hi, i + 1, std::memory_order_acq_rel,
                           std::memory_order_relaxed)) {
                }
                return;
            }
        }
    }
}

void ConditionNotifier::ReleaseListenerSlot() {
    if (indicator_ != nullptr && slot_index_ >= 0 &&
        slot_index_ < static_cast<int32_t>(kMaxListeners)) {
        auto& slot = indicator_->listeners[slot_index_];
        slot.sleeping.store(0, std::memory_order_release);
        slot.channel_mask.store(0, std::memory_order_release);
        slot.futex_word.fetch_add(1, std::memory_order_release);
        WakeAll(&slot.futex_word);
        slot.pid.store(0, std::memory_order_release);
        slot_index_ = -1;
    }
}

void ConditionNotifier::RegisterChannel(uint64_t channel_id) {
    if (indicator_ == nullptr || slot_index_ < 0 ||
        slot_index_ >= static_cast<int32_t>(kMaxListeners)) {
        return;
    }
    auto& slot = indicator_->listeners[slot_index_];
    const uint64_t bit = ChannelBit(channel_id);
    if (!has_registered_channel_) {
        has_registered_channel_ = true;
        slot.channel_mask.store(bit, std::memory_order_release);
    } else {
        slot.channel_mask.fetch_or(bit, std::memory_order_release);
    }
}

void ConditionNotifier::Shutdown() {
    if (is_shutdown_.exchange(true)) {
        return;
    }

    if (indicator_ != nullptr) {
        ReleaseListenerSlot();
        indicator_->fallback_futex_seq.fetch_add(1, std::memory_order_release);
        WakeAll(&indicator_->fallback_futex_seq);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    Reset();
}

bool ConditionNotifier::Notify(const ReadableInfo& info) {
    if (is_shutdown_.load(std::memory_order_relaxed)) {
        ADEBUG << "notifier is shutdown.";
        return false;
    }

    const uint64_t seq =
        indicator_->next_seq.fetch_add(1, std::memory_order_acq_rel);
    const uint64_t idx = seq & (kBufLength - 1);
    indicator_->infos[idx] = info;
    indicator_->seqs[idx].store(seq, std::memory_order_release);

    // Targeted wakeup: only wake sleeping processes subscribed to this channel
    // hash bit, eliminating global FUTEX_WAKE(INT_MAX) thundering herd.
    const uint64_t bit = ChannelBit(info.channel_id());
    const uint32_t hi = std::min<uint32_t>(
        indicator_->active_slot_hi.load(std::memory_order_acquire),
        kMaxListeners);
    for (uint32_t i = 0; i < hi; ++i) {
        auto& slot = indicator_->listeners[i];
        if (slot.sleeping.load(std::memory_order_acquire) != 0 &&
            (slot.channel_mask.load(std::memory_order_relaxed) & bit) != 0) {
            slot.futex_word.fetch_add(1, std::memory_order_release);
            WakeOne(&slot.futex_word);
        }
    }

    if (indicator_->fallback_waiters.load(std::memory_order_acquire) > 0) {
        indicator_->fallback_futex_seq.fetch_add(1, std::memory_order_release);
        WakeAll(&indicator_->fallback_futex_seq);
    }

    return true;
}

int ConditionNotifier::PopPending(ReadableInfo* info) {
    if (indicator_ == nullptr || info == nullptr) {
        return 0;
    }
    uint64_t seq = indicator_->next_seq.load(std::memory_order_acquire);
    if (seq == next_seq_) {
        return 0;
    }
    const uint64_t idx = next_seq_ & (kBufLength - 1);
    const uint64_t actual_seq =
        indicator_->seqs[idx].load(std::memory_order_acquire);
    if (actual_seq >= next_seq_) {
        next_seq_ = actual_seq;
        *info = indicator_->infos[idx];
        ++next_seq_;
        return 1;
    }
    return -1;
}

bool ConditionNotifier::TryListen(ReadableInfo* info) {
    if (info == nullptr || is_shutdown_.load(std::memory_order_relaxed)) {
        return false;
    }
    // A slot the writer has claimed but not published yet is not empty.
    // Spin a few pauses, then let the caller sleep in Listen().
    for (int i = 0; i < 64; ++i) {
        const int r = PopPending(info);
        if (r == 1) {
            return true;
        }
        if (r == 0) {
            return false;
        }
        CpuRelax();
    }
    return false;
}

void ConditionNotifier::WakeOne(std::atomic<uint32_t>* addr) {
#ifdef __linux__
    static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t),
                  "atomic<uint32_t> must match uint32_t for futex");
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAKE, 1,
            nullptr, nullptr, 0);
#else
    if (indicator_ == nullptr ||
        indicator_->wake_ready.load(std::memory_order_acquire) == 0) {
        return;
    }
    pthread_mutex_lock(&indicator_->wake_mu);
    pthread_cond_broadcast(&indicator_->wake_cv);
    pthread_mutex_unlock(&indicator_->wake_mu);
#endif
}

void ConditionNotifier::WakeAll(std::atomic<uint32_t>* addr) {
#ifdef __linux__
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAKE, INT_MAX,
            nullptr, nullptr, 0);
#else
    WakeOne(addr);
#endif
}

void ConditionNotifier::WaitWord(std::atomic<uint32_t>* addr, uint32_t expected,
                                 const struct timespec& abs_deadline) {
#ifdef __linux__
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAIT_BITSET,
            expected, &abs_deadline, nullptr, FUTEX_BITSET_MATCH_ANY);
#else
    if (indicator_ == nullptr ||
        indicator_->wake_ready.load(std::memory_order_acquire) == 0) {
        if (addr->load(std::memory_order_acquire) == expected) {
            std::this_thread::sleep_for(std::chrono::microseconds(25));
        }
        return;
    }

    struct timespec deadline = abs_deadline;
    if (indicator_->wake_clock != CLOCK_MONOTONIC) {
        struct timespec mono_now;
        struct timespec real_now;
        clock_gettime(CLOCK_MONOTONIC, &mono_now);
        clock_gettime(CLOCK_REALTIME, &real_now);
        const int64_t delta_ns =
            (abs_deadline.tv_sec - mono_now.tv_sec) * 1000000000LL +
            (static_cast<int64_t>(abs_deadline.tv_nsec) - mono_now.tv_nsec);
        if (delta_ns <= 0) {
            return;
        }
        int64_t rt_ns = real_now.tv_sec * 1000000000LL + real_now.tv_nsec +
                        delta_ns;
        deadline.tv_sec = static_cast<time_t>(rt_ns / 1000000000LL);
        deadline.tv_nsec = static_cast<long>(rt_ns % 1000000000LL);
    }

    pthread_mutex_lock(&indicator_->wake_mu);
    while (addr->load(std::memory_order_acquire) == expected) {
        struct timespec now;
        clock_gettime(static_cast<clockid_t>(indicator_->wake_clock), &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
            break;
        }
        const int rc = pthread_cond_timedwait(&indicator_->wake_cv,
                                              &indicator_->wake_mu, &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    pthread_mutex_unlock(&indicator_->wake_mu);
#endif
}

bool ConditionNotifier::Listen(int timeout_ms, ReadableInfo* info) {
    if (info == nullptr) {
        AERROR << "info nullptr.";
        return false;
    }

    if (is_shutdown_.load(std::memory_order_relaxed)) {
        ADEBUG << "notifier is shutdown.";
        return false;
    }

    // Fast path: message already queued (avoid clock_gettime syscall).
    int r = PopPending(info);
    if (r == 1) {
        return true;
    }

    struct timespec abs_deadline;
    clock_gettime(CLOCK_MONOTONIC, &abs_deadline);
    if (timeout_ms > 0) {
        const int64_t ns = static_cast<int64_t>(abs_deadline.tv_nsec) +
                           static_cast<int64_t>(timeout_ms % 1000) * 1000000LL;
        abs_deadline.tv_sec += timeout_ms / 1000 + ns / 1000000000LL;
        abs_deadline.tv_nsec = ns % 1000000000LL;
    }

    auto expired = [&]() -> bool {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        return (now.tv_sec > abs_deadline.tv_sec) ||
               (now.tv_sec == abs_deadline.tv_sec &&
                now.tv_nsec >= abs_deadline.tv_nsec);
    };

    while (!is_shutdown_.load(std::memory_order_relaxed)) {
        r = PopPending(info);
        if (r == 1) {
            return true;
        }
        if (r == -1) {
            CpuRelax();
            continue;
        }

        // Adaptive spin: short when idle (0% CPU), scales up to 1024 pauses
        // during hot ping-pong/burst traffic to avoid kernel futex wakeup tail.
        const uint32_t spins = hot_spin_budget_;
        for (uint32_t spin = 0; spin < spins; ++spin) {
            CpuRelax();
            r = PopPending(info);
            if (r == 1) {
                if (hot_spin_budget_ < 1024) {
                    hot_spin_budget_ = std::min<uint32_t>(1024, hot_spin_budget_ * 2);
                }
                return true;
            }
            if (r == -1) {
                break;
            }
        }
        if (r == -1) {
            continue;
        }

        if (timeout_ms <= 0 || expired()) {
            hot_spin_budget_ = 64;
            return false;
        }

        // Entering kernel sleep: decay spin budget so idle listeners stay cool.
        hot_spin_budget_ = 64;

        if (slot_index_ >= 0 &&
            slot_index_ < static_cast<int32_t>(kMaxListeners)) {
            auto& slot = indicator_->listeners[slot_index_];
            const uint32_t fw = slot.futex_word.load(std::memory_order_acquire);
            slot.sleeping.store(1, std::memory_order_seq_cst);
            // Re-check next_seq after publishing sleeping=1 to prevent lost
            // wakeups.
            if (!is_shutdown_.load(std::memory_order_relaxed) &&
                indicator_->next_seq.load(std::memory_order_acquire) ==
                    next_seq_) {
                WaitWord(&slot.futex_word, fw, abs_deadline);
            }
            slot.sleeping.store(0, std::memory_order_release);
        } else {
            const uint32_t fseq =
                indicator_->fallback_futex_seq.load(std::memory_order_acquire);
            indicator_->fallback_waiters.fetch_add(1, std::memory_order_acq_rel);
            if (!is_shutdown_.load(std::memory_order_relaxed) &&
                indicator_->next_seq.load(std::memory_order_acquire) ==
                    next_seq_) {
                WaitWord(&indicator_->fallback_futex_seq, fseq, abs_deadline);
            }
            indicator_->fallback_waiters.fetch_sub(1, std::memory_order_release);
        }
    }
    return false;
}

bool ConditionNotifier::Init() {
    return OpenOrCreate();
}

bool ConditionNotifier::OpenOrCreate() {
    // create managed_shm_
    int retry = 0;
    int shmid = 0;
    while (retry < 2) {
        shmid = shmget(key_, shm_size_, 0644 | IPC_CREAT | IPC_EXCL);
        if (shmid != -1) {
            break;
        }

        if (EINVAL == errno) {
            AINFO << "need larger space, recreate.";
            Reset();
            Remove();
            ++retry;
        } else if (EEXIST == errno) {
            ADEBUG << "shm already exist, open only.";
            return OpenOnly();
        } else {
            break;
        }
    }

    if (shmid == -1) {
        AERROR << "create shm failed, error code: " << strerror(errno);
        return false;
    }

    // attach managed_shm_
    managed_shm_ = shmat(shmid, nullptr, 0);
    if (managed_shm_ == reinterpret_cast<void*>(-1)) {
        AERROR << "attach shm failed.";
        shmctl(shmid, IPC_RMID, 0);
        return false;
    }

    // create indicator_
    indicator_ = new (managed_shm_) Indicator();
    if (indicator_ == nullptr) {
        AERROR << "create indicator failed.";
        shmdt(managed_shm_);
        managed_shm_ = nullptr;
        shmctl(shmid, IPC_RMID, 0);
        return false;
    }

    ADEBUG << "open or create true.";
    return true;
}

bool ConditionNotifier::OpenOnly() {
    // get managed_shm_
    int shmid = shmget(key_, 0, 0644);
    if (shmid == -1) {
        AERROR << "get shm failed, error: " << strerror(errno);
        return false;
    }

    // attach managed_shm_
    managed_shm_ = shmat(shmid, nullptr, 0);
    if (managed_shm_ == reinterpret_cast<void*>(-1)) {
        AERROR << "attach shm failed, error: " << strerror(errno);
        return false;
    }

    // get indicator_
    indicator_ = reinterpret_cast<Indicator*>(managed_shm_);
    if (indicator_ == nullptr) {
        AERROR << "get indicator failed.";
        shmdt(managed_shm_);
        managed_shm_ = nullptr;
        return false;
    }

    ADEBUG << "open true.";
    return true;
}

bool ConditionNotifier::Remove() {
    int shmid = shmget(key_, 0, 0644);
    if (shmid == -1 || shmctl(shmid, IPC_RMID, 0) == -1) {
        AERROR << "remove shm failed, error code: " << strerror(errno);
        return false;
    }
    ADEBUG << "remove success.";

    return true;
}

void ConditionNotifier::Reset() {
    indicator_ = nullptr;
    if (managed_shm_ != nullptr) {
        shmdt(managed_shm_);
        managed_shm_ = nullptr;
    }
}

}  // namespace transport
}  // namespace autolink
