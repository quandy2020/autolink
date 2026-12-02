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

#include <algorithm>
#include <functional>
#include <memory>
#include <vector>

#include "autolink/common/global_data.hpp"
#include "autolink/common/log.hpp"
#include "autolink/data/data_notifier.hpp"

namespace autolink {
namespace data {

using autolink::common::GlobalData;

template <typename T>
class ChannelBuffer
{
public:
    using BufferType = CacheBuffer<std::shared_ptr<T>>;
    ChannelBuffer(uint64_t channel_id, BufferType* buffer)
        : channel_id_(channel_id), buffer_(buffer) {}

    bool Fetch(uint64_t* index, std::shared_ptr<T>& m);  // NOLINT
    bool Fetch(uint64_t* index, std::shared_ptr<T>& m, bool read_fifo);  // NOLINT
    // Like Fetch, but moves the shared_ptr out of the consumed slot (and clears
    // any skipped slots) so large heap buffers and zero-copy SHM chunk locks
    // are released immediately instead of staying pinned for `queue_size` msgs.
    bool Take(uint64_t* index, std::shared_ptr<T>& m,
              bool read_fifo = false);  // NOLINT

    bool Latest(std::shared_ptr<T>& m);  // NOLINT

    bool FetchMulti(uint64_t fetch_size, std::vector<std::shared_ptr<T>>* vec);

    uint64_t channel_id() const {
        return channel_id_;
    }
    std::shared_ptr<BufferType> Buffer() const {
        return buffer_;
    }

private:
    uint64_t channel_id_;
    std::shared_ptr<BufferType> buffer_;
};

template <typename T>
bool ChannelBuffer<T>::Fetch(uint64_t* index,
                             std::shared_ptr<T>& m) {  // NOLINT
    return Fetch(index, m, false);
}

template <typename T>
bool ChannelBuffer<T>::Fetch(uint64_t* index, std::shared_ptr<T>& m,
                             bool read_fifo) {  // NOLINT
    std::lock_guard<std::mutex> lock(buffer_->Mutex());
    if (buffer_->Empty()) {
        return false;
    }

    if (*index == 0) {
        *index = read_fifo ? buffer_->Head() : buffer_->Tail();
    } else if (*index == buffer_->Tail() + 1) {
        return false;
    } else if (*index < buffer_->Head()) {
        auto interval = buffer_->Tail() - *index;
        ADEBUG << "channel[" << GlobalData::GetChannelById(channel_id_) << "] "
               << "read buffer overflow, drop_message[" << interval
               << "] pre_index[" << *index << "] current_index["
               << buffer_->Tail() << "] ";
        *index = read_fifo ? buffer_->Head() : buffer_->Tail();
    }
    m = buffer_->at(*index);
    return true;
}

template <typename T>
bool ChannelBuffer<T>::Take(uint64_t* index, std::shared_ptr<T>& m,
                            bool read_fifo) {  // NOLINT
    std::lock_guard<std::mutex> lock(buffer_->Mutex());
    if (buffer_->Empty()) {
        return false;
    }

    const uint64_t head = buffer_->Head();
    const uint64_t tail = buffer_->Tail();
    uint64_t prev = *index;
    if (*index == 0) {
        *index = read_fifo ? head : tail;
    } else if (*index == tail + 1) {
        return false;
    } else if (*index < head) {
        auto interval = tail - *index;
        ADEBUG << "channel[" << GlobalData::GetChannelById(channel_id_) << "] "
               << "read buffer overflow, drop_message[" << interval
               << "] pre_index[" << *index << "] current_index[" << tail
               << "] ";
        *index = read_fifo ? head : tail;
    }
    // Clear any skipped unread slots between max(prev, head) and *index so
    // dropped messages release memory / SHM read locks promptly.
    const uint64_t clear_begin = (prev > head) ? prev : head;
    for (uint64_t i = clear_begin; i < *index; ++i) {
        (*buffer_)[i].reset();
    }
    m = std::move((*buffer_)[*index]);
    return true;
}

template <typename T>
bool ChannelBuffer<T>::Latest(std::shared_ptr<T>& m) {  // NOLINT
    std::lock_guard<std::mutex> lock(buffer_->Mutex());
    if (buffer_->Empty()) {
        return false;
    }

    m = buffer_->Back();
    return true;
}

template <typename T>
bool ChannelBuffer<T>::FetchMulti(uint64_t fetch_size,
                                  std::vector<std::shared_ptr<T>>* vec) {
    std::lock_guard<std::mutex> lock(buffer_->Mutex());
    if (buffer_->Empty()) {
        return false;
    }

    auto num = std::min(buffer_->Size(), fetch_size);
    vec->reserve(num);
    for (auto index = buffer_->Tail() - num + 1; index <= buffer_->Tail();
         ++index) {
        vec->emplace_back(buffer_->at(index));
    }
    return true;
}

}  // namespace data
}  // namespace autolink
