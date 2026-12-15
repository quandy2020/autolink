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

#include <atomic>
#include <cstdint>

namespace autolink {
namespace transport {

class alignas(64) Block
{
    friend class Segment;

public:
    Block();
    ~Block();

    uint64_t msg_size() const {
        return msg_size_;
    }
    void set_msg_size(uint64_t msg_size) {
        msg_size_ = msg_size;
    }

    uint64_t msg_info_size() const {
        return msg_info_size_;
    }
    void set_msg_info_size(uint64_t msg_info_size) {
        msg_info_size_ = msg_info_size;
    }

    uint64_t generation() const {
        return generation_.load(std::memory_order_acquire);
    }
    void ReleaseReadLock();

    static const int32_t kRWLockFree;
    static const int32_t kWriteExclusive;
    static const int32_t kMaxTryLockTimes;

private:
    bool TryLockForWrite();
    // Drop stale readers (Foxglove holding every block) and take exclusive
    // write. No-op if the block is free or already being written.
    bool StealWriteLockFromReaders();
    bool TryLockForRead(uint64_t expected_gen = 0);
    // Releases exclusive write lock; when `published` is true, bumps generation_
    // so readers can detect ABA/wrap-around in O(1). Returns new generation.
    uint64_t ReleaseWriteLock(bool published = true);
    // Atomically converts an exclusive write lock (-1) into a published read
    // lock (+1) while bumping generation_, enabling zero-copy handoff to
    // in-process subscribers without any overwrite window.
    uint64_t ConvertWriteToReadLock();

    std::atomic<int32_t> lock_num_ = {0};
    std::atomic<uint64_t> generation_ = {0};

    uint64_t msg_size_;
    uint64_t msg_info_size_;
};

static_assert(sizeof(Block) <= 1024, "Block must fit within ShmConf::BLOCK_SIZE");

}  // namespace transport
}  // namespace autolink
