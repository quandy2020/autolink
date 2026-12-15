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

#include "autolink/transport/shm/segment.hpp"

#include <algorithm>
#include <limits>
#include <thread>

#include "autolink/common/log.hpp"
#include "autolink/common/util.hpp"
#include "autolink/transport/shm/shm_conf.hpp"

namespace autolink {
namespace transport {

Segment::Segment(uint64_t channel_id)
    : init_(false),
      conf_(),
      channel_id_(channel_id),
      state_(nullptr),
      blocks_(nullptr),
      arena_blocks_(nullptr),
      managed_shm_(nullptr),
      block_buf_lock_(),
      arena_block_buf_lock_(),
      block_buf_addrs_(),
      arena_block_buf_addrs_() {}

bool Segment::AcquireBlockToWrite(std::size_t msg_size,
                                  WritableBlock* writable_block) {
    RETURN_VAL_IF_NULL(writable_block, false);
    if (!init_ && !OpenOrCreate()) {
        AERROR << "create shm failed, can't write now.";
        return false;
    }

    bool result = true;
    if (state_->need_remap()) {
        result = Remap();
    }

    if (msg_size > conf_.ceiling_msg_size()) {
        // Ceiling tiers top out at MESSAGE_SIZE_MORE. Recreate(msg) when
        // msg_size is larger still yields the same ceiling — Remove()+Open
        // then writes past the block (or spins) and starves every peer on
        // that channel (trajectory / cloud_map "Write failed").
        const uint64_t max_ceiling = ShmConf::MaxCeilingMessageSize();
        if (msg_size > max_ceiling) {
            AERROR << "msg_size: " << msg_size
                   << " exceeds SHM hard cap " << max_ceiling
                   << " (ceiling=" << conf_.ceiling_msg_size()
                   << "); drop write instead of recreate.";
            return false;
        }
        ShmConf next_conf(msg_size);
        if (next_conf.ceiling_msg_size() <= conf_.ceiling_msg_size()) {
            AERROR << "msg_size: " << msg_size
                   << " needs larger SHM but ceiling already "
                   << conf_.ceiling_msg_size() << "; drop write.";
            return false;
        }
        AINFO_EVERY(20) << "shm recreate msg_size=" << msg_size
                        << " was=" << conf_.ceiling_msg_size();
        result = Recreate(msg_size);
    }

    if (!result) {
        AERROR << "segment update failed.";
        return false;
    }

    const int32_t index = GetNextWritableBlockIndex();
    if (index < 0) {
        AERROR_EVERY(50) << "acquire writable shm block failed (all blocks busy).";
        return false;
    }
    writable_block->index = static_cast<uint32_t>(index);
    writable_block->block = &blocks_[writable_block->index];
    writable_block->buf = block_buf_addrs_[writable_block->index];
    return true;
}

bool Segment::AcquireArenaBlockToWrite(std::size_t msg_size,
                                       WritableBlock* writable_block) {
    RETURN_VAL_IF_NULL(writable_block, false);
    if (!init_ && !OpenOrCreate()) {
        AERROR << "create shm failed, can't write now.";
        return false;
    }

    if (state_->need_remap()) {
        Remap();
    }

    const int32_t index = GetNextArenaWritableBlockIndex();
    if (index < 0) {
        AERROR << "acquire writable arena shm block failed (all blocks busy).";
        return false;
    }
    writable_block->index = static_cast<uint32_t>(index);
    writable_block->block = &arena_blocks_[writable_block->index];
    writable_block->buf = arena_block_buf_addrs_[writable_block->index];
    return true;
}

uint64_t Segment::ReleaseWrittenBlock(const WritableBlock& writable_block,
                                      bool published) {
    auto index = writable_block.index;
    if (index >= conf_.block_num()) {
        return 0;
    }
    return blocks_[index].ReleaseWriteLock(published);
}

uint64_t Segment::CommitWrittenBlockForLocalRead(
    const WritableBlock& writable_block) {
    auto index = writable_block.index;
    if (index >= conf_.block_num()) {
        return 0;
    }
    return blocks_[index].ConvertWriteToReadLock();
}

void Segment::ReleaseArenaWrittenBlock(const WritableBlock& writable_block) {
    auto index = writable_block.index;
    if (index >= ShmConf::ARENA_BLOCK_NUM) {
        return;
    }
    arena_blocks_[index].ReleaseWriteLock(true);
}

bool Segment::AcquireBlockToRead(ReadableBlock* readable_block) {
    RETURN_VAL_IF_NULL(readable_block, false);
    if (!init_ && !OpenOnly()) {
        AERROR << "failed to open shared memory, can't read now.";
        return false;
    }

    // Recreate() unlinks the previous mapping and can shrink block_num
    // (16 MiB → 16 blocks, 128 MiB → 8). Remap before the index check so
    // a still-valid old index is not rejected, and stale notifier indices
    // from the previous layout are dropped without an error flood.
    if (state_ != nullptr && state_->need_remap()) {
        if (!Remap()) {
            AERROR << "segment update failed.";
            return false;
        }
    }

    const auto index = readable_block->index;
    if (index >= conf_.block_num() || index >= block_buf_addrs_.size()) {
        AWARN_EVERY(50) << "stale shm block_index[" << index
                        << "] block_num=" << conf_.block_num();
        return false;
    }

    if (!blocks_[index].TryLockForRead(readable_block->generation)) {
        return false;
    }
    const uint64_t payload = blocks_[index].msg_size();
    const uint64_t info = blocks_[index].msg_info_size();
    if (payload > conf_.block_buf_size() ||
        info > conf_.block_buf_size() ||
        payload + info > conf_.block_buf_size()) {
        blocks_[index].ReleaseReadLock();
        AWARN_EVERY(50) << "shm payload exceeds block cap payload=" << payload
                        << " info=" << info
                        << " cap=" << conf_.block_buf_size();
        return false;
    }
    readable_block->block = blocks_ + index;
    readable_block->buf = block_buf_addrs_[index];
    readable_block->hold_read_lock = true;
    return true;
}

bool Segment::AcquireArenaBlockToRead(ReadableBlock* readable_block) {
    RETURN_VAL_IF_NULL(readable_block, false);
    if (!init_ && !OpenOnly()) {
        AERROR << "failed to open shared memory, can't read now.";
        return false;
    }

    auto index = readable_block->index;
    if (index >= ShmConf::ARENA_BLOCK_NUM) {
        AERROR << "invalid arena block_index[" << index << "].";
        return false;
    }

    bool result = true;
    if (state_->need_remap()) {
        result = Remap();
    }

    if (!result) {
        AERROR << "segment update failed.";
        return false;
    }

    if (!arena_blocks_[index].TryLockForRead()) {
        return false;
    }
    readable_block->block = arena_blocks_ + index;
    readable_block->buf = arena_block_buf_addrs_[index];
    return true;
}

void Segment::ReleaseArenaReadBlock(const ReadableBlock& readable_block) {
    auto index = readable_block.index;
    if (index >= ShmConf::ARENA_BLOCK_NUM) {
        return;
    }
    arena_blocks_[index].ReleaseReadLock();
}

void Segment::ReleaseReadBlock(const ReadableBlock& readable_block) {
    if (!readable_block.hold_read_lock) {
        return;
    }
    readable_block.hold_read_lock = false;
    auto index = readable_block.index;
    if (index >= conf_.block_num()) {
        return;
    }
    blocks_[index].ReleaseReadLock();
}

bool Segment::InitOnly(uint64_t message_size) {
    if (init_) {
        return true;
    }
    conf_.Update(message_size);
    if (!OpenOrCreate()) {
        return false;
    }
    return true;
}

void* Segment::GetManagedShm() {
    return managed_shm_;
}

bool Segment::LockBlockForWriteByIndex(uint64_t block_index) {
    if (block_index >= conf_.block_num()) {
        return false;
    }
    return blocks_[block_index].TryLockForWrite();
}

bool Segment::ReleaseBlockForWriteByIndex(uint64_t block_index) {
    if (block_index >= conf_.block_num()) {
        return false;
    }
    blocks_[block_index].ReleaseWriteLock();
    return true;
}

bool Segment::LockBlockForReadByIndex(uint64_t block_index) {
    if (block_index >= conf_.block_num()) {
        return false;
    }
    return blocks_[block_index].TryLockForRead();
}

bool Segment::ReleaseBlockForReadByIndex(uint64_t block_index) {
    if (block_index >= conf_.block_num()) {
        return false;
    }
    blocks_[block_index].ReleaseReadLock();
    return true;
}

bool Segment::LockArenaBlockForWriteByIndex(uint64_t block_index) {
    if (block_index >= ShmConf::ARENA_BLOCK_NUM) {
        return false;
    }
    return arena_blocks_[block_index].TryLockForWrite();
}

bool Segment::ReleaseArenaBlockForWriteByIndex(uint64_t block_index) {
    if (block_index >= ShmConf::ARENA_BLOCK_NUM) {
        return false;
    }
    arena_blocks_[block_index].ReleaseWriteLock();
    return true;
}

bool Segment::LockArenaBlockForReadByIndex(uint64_t block_index) {
    if (block_index >= ShmConf::ARENA_BLOCK_NUM) {
        return false;
    }
    return arena_blocks_[block_index].TryLockForRead();
}

bool Segment::ReleaseArenaBlockForReadByIndex(uint64_t block_index) {
    if (block_index >= ShmConf::ARENA_BLOCK_NUM) {
        return false;
    }
    arena_blocks_[block_index].ReleaseReadLock();
    return true;
}

bool Segment::Destroy() {
    if (!init_) {
        return true;
    }
    init_ = false;

    try {
        state_->DecreaseReferenceCounts();
        uint32_t reference_counts = state_->reference_counts();
        if (reference_counts == 0) {
            return Remove();
        }
    } catch (...) {
        AERROR << "exception.";
        return false;
    }
    ADEBUG << "destroy.";
    return true;
}

bool Segment::Remap() {
    init_ = false;
    ADEBUG << "before reset.";
    Reset();
    ADEBUG << "after reset.";
    return OpenOnly();
}

bool Segment::Recreate(const uint64_t& msg_size) {
    init_ = false;
    state_->set_need_remap(true);
    Reset();
    Remove();
    conf_.Update(msg_size);
    return OpenOrCreate();
}

int32_t Segment::GetNextWritableBlockIndex() {
    const auto block_num = conf_.block_num();
    if (block_num == 0) {
        return -1;
    }
    // One sequential pass from the next sequence index. Random CAS with
    // replacement (old 2×block_num tries) missed the only free slot when
    // block_num is 8 and Foxglove still holds the other seven.
    const uint32_t start = state_->FetchAddSeq(1) % block_num;
    for (uint32_t n = 0; n < block_num; ++n) {
        const uint32_t try_idx = (start + n) % block_num;
        if (blocks_[try_idx].TryLockForWrite()) {
            return static_cast<int32_t>(try_idx);
        }
    }
    // Do not steal a reader-held block: Foxglove/bridge parse in place, and
    // overwriting that buffer is a SIGSEGV in the reader.
    AWARN_EVERY(50) << "no writable shm block (block_num=" << block_num
                    << ")";
    return -1;
}

int32_t Segment::GetNextArenaWritableBlockIndex() {
    const auto block_num = ShmConf::ARENA_BLOCK_NUM;
    const uint32_t max_tries = std::max<uint32_t>(block_num * 2u, 16u);
    for (uint32_t n = 0; n < max_tries; ++n) {
        uint32_t try_idx = state_->FetchAddArenaSeq(1) % block_num;
        if (arena_blocks_[try_idx].TryLockForWrite()) {
            return static_cast<int32_t>(try_idx);
        }
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
        asm volatile("yield" ::: "memory");
#endif
    }
    AERROR << "no writable arena shm block after " << max_tries << " tries";
    return -1;
}

}  // namespace transport
}  // namespace autolink
