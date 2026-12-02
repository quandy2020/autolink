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

#pragma once

#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#ifndef __linux__
#include <pthread.h>
#endif

#include "autolink/common/macros.hpp"
#include "autolink/transport/shm/notifier_base.hpp"

namespace autolink {
namespace transport {

const uint32_t kBufLength = 4096;
static_assert((kBufLength & (kBufLength - 1)) == 0,
              "kBufLength must be a power of two");

class ConditionNotifier : public NotifierBase
{
    static constexpr uint32_t kMaxListeners = 64;
    static constexpr uint64_t kWildcardMask = ~0ULL;

    struct alignas(64) ListenerSlot {
        std::atomic<int32_t> pid{0};
        std::atomic<uint32_t> sleeping{0};
        std::atomic<uint32_t> futex_word{0};
        std::atomic<uint64_t> channel_mask{0};
    };

    struct Indicator {
        alignas(64) std::atomic<uint64_t> next_seq{0};
        alignas(64) std::atomic<uint32_t> fallback_futex_seq{0};
        std::atomic<uint32_t> fallback_waiters{0};
        std::atomic<uint32_t> active_slot_hi{0};
#ifndef __linux__
        // Process-shared condvar. Linux keeps the futex words above and does
        // not use these fields, so the v3 segment layout stays unchanged.
        pthread_mutex_t wake_mu;
        pthread_cond_t wake_cv;
        std::atomic<uint32_t> wake_ready{0};
        uint32_t wake_clock{CLOCK_REALTIME};
#endif
        ListenerSlot listeners[kMaxListeners];
        ReadableInfo infos[kBufLength];
        std::atomic<uint64_t> seqs[kBufLength];

        Indicator() {
            for (uint32_t i = 0; i < kBufLength; ++i) {
                seqs[i].store(0, std::memory_order_relaxed);
            }
#ifndef __linux__
            wake_ready.store(0, std::memory_order_relaxed);
            wake_clock = CLOCK_REALTIME;
            pthread_mutexattr_t mattr;
            pthread_mutexattr_init(&mattr);
            pthread_mutexattr_setpshared(&mattr, PTHREAD_PROCESS_SHARED);
            if (pthread_mutex_init(&wake_mu, &mattr) != 0) {
                pthread_mutexattr_destroy(&mattr);
                return;
            }
            pthread_mutexattr_destroy(&mattr);

            pthread_condattr_t cattr;
            pthread_condattr_init(&cattr);
            pthread_condattr_setpshared(&cattr, PTHREAD_PROCESS_SHARED);
#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
            if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0) {
                wake_clock = CLOCK_MONOTONIC;
            }
#endif
            if (pthread_cond_init(&wake_cv, &cattr) != 0) {
                pthread_condattr_destroy(&cattr);
                pthread_mutex_destroy(&wake_mu);
                return;
            }
            pthread_condattr_destroy(&cattr);
            wake_ready.store(1, std::memory_order_release);
#endif
        }
    };

public:
    virtual ~ConditionNotifier();

    void Shutdown() override;
    bool Notify(const ReadableInfo& info) override;
    bool Listen(int timeout_ms, ReadableInfo* info) override;
    bool TryListen(ReadableInfo* info) override;
    void RegisterChannel(uint64_t channel_id) override;

    static const char* Type() {
        return "condition";
    }

private:
    bool Init();
    bool OpenOrCreate();
    bool OpenOnly();
    bool Remove();
    void Reset();
    void ClaimListenerSlot();
    void ReleaseListenerSlot();
    // 1 = popped, 0 = empty, -1 = writer still filling the slot.
    int PopPending(ReadableInfo* info);
    void WakeOne(std::atomic<uint32_t>* addr);
    void WakeAll(std::atomic<uint32_t>* addr);
    void WaitWord(std::atomic<uint32_t>* addr, uint32_t expected,
                  const struct timespec& abs_deadline);

    key_t key_ = 0;
    void* managed_shm_ = nullptr;
    size_t shm_size_ = 0;
    Indicator* indicator_ = nullptr;
    uint64_t next_seq_ = 0;
    int32_t slot_index_ = -1;
    bool has_registered_channel_ = false;
    uint32_t hot_spin_budget_ = 256;
    std::atomic<bool> is_shutdown_ = {false};

    DECLARE_SINGLETON(ConditionNotifier)
};

}  // namespace transport
}  // namespace autolink
