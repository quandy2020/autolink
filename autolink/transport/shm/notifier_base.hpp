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

#include <memory>

#include "autolink/transport/shm/readable_info.hpp"

namespace autolink {
namespace transport {

class NotifierBase;
using NotifierPtr = NotifierBase*;

class NotifierBase
{
public:
    virtual ~NotifierBase() = default;

    virtual void Shutdown() = 0;
    virtual bool Notify(const ReadableInfo& info) = 0;
    virtual bool Listen(int timeout_ms, ReadableInfo* info) = 0;
    // Non-blocking pop. Default is Listen(0); notifiers with a local ring
    // override this so a drain loop does not spin when the ring is empty.
    virtual bool TryListen(ReadableInfo* info) {
        return Listen(0, info);
    }
    // Optional: hint which channel_id this process subscribes to so notifiers
    // can perform targeted wakeups instead of waking unrelated processes.
    virtual void RegisterChannel(uint64_t channel_id) {
        (void)channel_id;
    }
};

}  // namespace transport
}  // namespace autolink
